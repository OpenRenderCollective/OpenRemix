#!/usr/bin/env python3
"""Generate the renderer's embedded SPIR-V at build time, or regenerate or verify the committed NRD and FSR 3.1 SPIR-V.

The build (src/native/meson.build) runs it with the pinned tools of toolchain.py; its output is not committed."""
import argparse
import array
import json
import lzma
import functools
import hashlib
import os
from pathlib import Path
import re
import sys
import subprocess
import tempfile
import threading
import time
import nrd
import stage_cache
import fsr31

ROOT = Path(__file__).resolve().parents[2]
# Where the generated backends are written and read (--output): the build passes its
# src/native, so the sources' "pathtrace/shaders/embedded.h" includes find them.
OUTPUT = ROOT / '_work/shaders/src/native'
# Every file a glslang compile read (--depfile).
DEPENDENCIES = set()
_dependencies_lock = threading.Lock()
# Backends whose SPIR-V is optimized with spirv-opt (per-function, without
# exhaustive inlining) and stored XZ-compressed in embedded.bin. Leaving
# function boundaries intact keeps SPIR-V 5-10x smaller so Vulkan specialization
# constants prune dead branches before the driver's own inliner runs, cutting
# cold compile times ~1.6x and GPU local-memory spills 2-9x.
OPTIMIZED = {'pathtrace'}
# Offline transport benefits from inlining too, but retains its word-array ABI.
INLINED = {'bake'}
# Optimize the expensive depth-primed world shaders without expanding every
# auxiliary pass. Keep their readable GLSL and the existing word-array ABI.
# False (generate.py --no-optimize, -Dshader_optimize=false): no stage goes through spirv-opt,
# for iterating on shaders: the path tracer's then build in about a minute instead of about ten,
# and the driver takes about twice as long to compile them. Releases keep it on.
OPTIMIZE = True
# spirv-opt -O's passes (SPIRV-Tools' RegisterPerformancePasses), for the pinned revision only:
# run as segments, one process each, they write -O's output byte for byte, and a stage holds its
# memory only while a segment needs it. In one process a large path-tracing stage keeps its 10 GB
# peak (the first redundancy elimination, 13 of its 86 s) for its whole run, which let two such
# stages run at once; in segments the scheduler runs as many as the segments' peaks allow.
O_PASSES_REVISION = '0539c81f69a3daeb706fd3477dca61435b475156'
O_PASSES = ['--wrap-opkill', '--eliminate-dead-branches', '--merge-return', '--inline-entry-points-exhaustive',
            '--eliminate-dead-functions', '--eliminate-dead-code-aggressive', '--private-to-local',
            '--eliminate-local-single-block', '--eliminate-local-single-store', '--eliminate-dead-code-aggressive',
            '--scalar-replacement=0', '--convert-local-access-chains', '--eliminate-local-single-block',
            '--eliminate-local-single-store', '--eliminate-dead-code-aggressive', '--eliminate-local-multi-store',
            '--eliminate-dead-code-aggressive', '--ccp', '--eliminate-dead-code-aggressive', '--loop-unroll',
            '--eliminate-dead-branches', '--redundancy-elimination', '--combine-access-chains',
            '--simplify-instructions', '--scalar-replacement=0', '--convert-local-access-chains',
            '--eliminate-local-single-block', '--eliminate-local-single-store', '--eliminate-dead-code-aggressive',
            '--ssa-rewrite', '--eliminate-dead-code-aggressive', '--vector-dce', '--eliminate-dead-inserts',
            '--eliminate-dead-branches', '--simplify-instructions', '--if-conversion', '--copy-propagate-arrays',
            '--reduce-load-size', '--eliminate-dead-code-aggressive', '--merge-blocks', '--redundancy-elimination',
            '--eliminate-dead-branches', '--merge-blocks', '--simplify-instructions']
# Per-function performance passes for pathtrace (same as spirv-opt -O without
# --inline-entry-points-exhaustive and premature --loop-unroll, so specialization
# constants eliminate dead paths before the driver inlines).
PATHTRACE_O_PASSES = [p for p in O_PASSES if p not in ('--inline-entry-points-exhaustive', '--loop-unroll')]
# Split at the two redundancy eliminations, the peaks (10 and 6 GB against 3 GB for the rest).
O_SEGMENTS = [O_PASSES[:21], O_PASSES[21:22], O_PASSES[22:40], O_PASSES[40:41], O_PASSES[41:]]
# Whether the tools' spirv-opt is the revision O_PASSES was read from (main()).
SEGMENTED = False
INLINED_STAGES = {('forward', 'prepassedFrag'), ('forward', 'prepassedSsrFrag'), ('forward', 'inlinePrepassedFrag'), ('forward', 'inlinePrepassedFragCube')}
# Convolution bloom's passes, in CONV_PASS order (postfx/shaders/convolution.comp).
CONVOLUTION_STAGES = ('convRows', 'convColumns', 'convNormalize', 'convRowsInverse', 'convMask', 'convPrefilter')
BACKENDS = {
    'styled_lighting': ('forward::styled_lighting', 'vulkan1.1', ('compose',)),
    'probe_batch_test': ('forward::test::probe_batch_input', 'vulkan1.1', ('query',)),
    'probe_batch': ('forward::probe_batch', 'vulkan1.1', ('gather',)),
    'sun_depth_test': ('forward::test::sun_depth_input', 'vulkan1.1', ('query',)),
    'cluster_test': ('forward::test::cluster_input', 'vulkan1.1', ('query',)),
    'shadow_test': ('forward::test::shadow_input', 'vulkan1.1', ('query',)),
    'style_test': ('forward::test::style_input', 'vulkan1.1', ('query',)),
    'probe_test': ('forward::test::probe_input', 'vulkan1.1', ('reflection', 'reflectionCube')),
    'mask_test': ('forward::test::mask_input', 'vulkan1.1', ('decode',)),
    'water_ray': ('forward::water::hardware', 'vulkan1.2', ('frag', 'liveDiffuse', 'liveDiffuseRay', 'composedDiffuse', 'composedDiffuseRay')),
    'water_test': ('forward::test::water_input', 'vulkan1.1', ('vert', 'frag', 'query', 'depth')),
    'water': ('forward::water', 'vulkan1.1', ('snapshot', 'snapshotSingle', 'vert', 'frag', 'overlayVert', 'overlayFrag', 'compositeFrag', 'compositeSingle')),
    'live_gi': ('forward::ray::gi', 'vulkan1.2', ('frag', 'guides', 'viewModel', 'viewModelEarly', 'composedFrag', 'composedGuides', 'composedViewModel', 'composedViewModelEarly')),
    'live_ray': ('forward::ray', 'vulkan1.2', ('launch', 'merge')),
    # Split Radiance Cascades: the compute build passes and the world fragment variants that read the probes.
    'cascades': ('forward::ray::cascades', 'vulkan1.2', ('insert', 'launch', 'deposit', 'summary', 'link', 'merge', 'irradiance', 'frag', 'guides', 'viewModel', 'viewModelEarly',
                                                               'rayFrag', 'rayGuides', 'rayViewModel', 'rayViewModelEarly')),
    'bake': ('forward::bake', 'vulkan1.2', ('atlas', 'transport', 'parallel', 'radianceParallel', 'visibility', 'aggregate', 'aggregateParallel', 'receiverDirect', 'receiverDirectParallel', 'depth')),
    'forward_test': ('forward::test', 'vulkan1.2', ('comp', 'probes', 'water', 'coarseTransfer')),
    'forward': ('forward', 'vulkan1.1', ('vert', 'lightmapVert', 'frag', 'prepassedFrag', 'inlineFrag', 'inlinePrepassedFrag', 'viewModelFrag', 'viewModelEarlyFrag', 'cluster', 'clusterCovered', 'shadowVert', 'shadowFrag', 'opaqueDepthFrag', 'localShadowVert', 'localShadowFrag', 'depthBatchVert', 'depthBatchFrag', 'compositeVert', 'compositeFrag', 'compositeSingle', 'ssrFrag', 'prepassedSsrFrag', 'ssrResolve', 'ssrResolveSingle', 'ssrReduce', 'ssrTrace', 'ssrFilter', 'ssrFilterSingle', 'opaqueCull', 'opaqueTiles', 'opaqueTilesSingle')),
    # Shared with the raster fallback, which supports Vulkan 1.1 devices.
    'postfx': ('postfx', 'vulkan1.1', ('meter', 'resolve', 'down', 'up',
                                       'blurInfo', 'blurTile', 'blurNeighbour', 'blurGather', 'blurGatherWide',
                                       *CONVOLUTION_STAGES)),
    'upscale': ('upscale', 'vulkan1.2', ('comp', 'vert', 'frag', 'hdr10', 'hdrUi', 'hostEdgeMask', 'hostEdge', 'xrEye', 'lighting')),
    'raster': ('raster', 'vulkan1.1', ('vert', 'frag', 'haloMask', 'haloVert', 'haloBlur', 'haloComposite', 'maskWithin', 'maskOverlay', 'spriteVert', 'spriteFrag', 'skyComposite', 'infectedVert', 'infectedFrag', 'linearAdd')),
    'pathtrace': ('trace', 'vulkan1.2', ('vert', 'frag', 'comp', 'temporal', 'transparency', 'temporalTransparency', 'frontGuides', 'psr', 'sharcPsr', 'psrShade', 'sharcPsrShade', 'regirPresample', 'volumeUpdate', 'orcaSparse', 'sharcOrcaSparse', 'singleTransparency', 'singleTemporalTransparency', 'sharcSingleTransparency', 'sharcSingleTemporalTransparency', 'confidence', 'gbufferVert', 'gbufferFrag', 'depthFrag', 'portalFrag', 'solidFrag', 'prepassFrag', 'testedFrag', 'sharcUpdate', 'sharcResolve', 'sharcQuery', 'sharcTransparency', 'sharcTemporal', 'sharcTemporalTransparency', 'sharcConfidence', 'sigmaTemporal', 'sharcSigmaTemporal', 'localTemporal', 'localSigmaTemporal', 'sharcLocalTemporal', 'sharcLocalSigmaTemporal', 'splitLocalTemporal', 'splitLocalSigmaTemporal', 'sharcSplitLocalTemporal', 'sharcSplitLocalSigmaTemporal', 'splitLocalDirect', 'splitRestirInitial', 'splitRestirSpatial', 'indirectTemporal', 'sharcIndirectTemporal', 'sharcIndirectFastTemporal', 'vertexAssemble', 'vertexSkin', 'vertexWound', 'sparseCompact', 'sparseArgs', 'sheetTiles', 'plainComposition', 'plainCompositionTemporal', 'indirect', 'sharcIndirect', 'sheetLighting', 'sheetLightingTemporal', 'sharcSheetLighting', 'sharcSheetLightingTemporal', 'wavefrontStartTemporal', 'wavefrontTraceTemporal', 'wavefrontShadeTemporal', 'wavefrontFinishTemporal', 'sharcWavefrontStartTemporal', 'sharcWavefrontTraceTemporal', 'sharcWavefrontShadeTemporal', 'sharcWavefrontFinishTemporal', 'wavefrontTailTemporal', 'sharcWavefrontTailTemporal', 'wavefrontArgs', 'wavefrontShadowTemporal', 'sharcWavefrontShadowTemporal', 'wavefrontShadeDeferTemporal', 'sharcWavefrontShadeDeferTemporal', 'wavefrontSkyTemporal', 'sharcWavefrontSkyTemporal', 'wavefrontShadePlainTemporal', 'sharcWavefrontShadePlainTemporal', 'wavefrontShadeDeferPlainTemporal', 'sharcWavefrontShadeDeferPlainTemporal', 'wavefrontLightsTemporal', 'wavefrontPeelTemporal', 'cameraFog', 'frontComposition', 'frontCompositionTemporal', 'sharcXrEye')),
    'denoise': ('denoise', 'vulkan1.2', ('comp', 'sigma', 'local', 'localSigma', 'splitLocal', 'splitLocalSigma')),
    'particles': ('particles', 'vulkan1.1', ('simulate', 'spawn', 'args', 'vert', 'frag', 'light', 'spawnTraced',
                                               'systemSimulate', 'systemBirth', 'systemFinish', 'systemPlace', 'systemResolve',
                                               'systemReflect', 'systemVert', 'systemFrag')),
}
# Reflection consumers share one image layout per device.
CUBE_VARIANTS = {
    'forward': ('inlineFrag', 'inlinePrepassedFrag', 'viewModelFrag', 'viewModelEarlyFrag',
                'ssrFilter', 'ssrFilterSingle'),
    'water': ('frag',),
    'water_ray': BACKENDS['water_ray'][2],
    'live_gi': ('viewModel', 'viewModelEarly', 'composedViewModel', 'composedViewModelEarly'),
    'cascades': ('viewModel', 'viewModelEarly', 'rayViewModel', 'rayViewModelEarly'),
}
for backend, variants in CUBE_VARIANTS.items():
    namespace, target, stages = BACKENDS[backend]
    BACKENDS[backend] = namespace, target, stages + tuple(stage + 'Cube' for stage in variants)

# Stages that need a newer target than their backend's (ray queries: SPIR-V 1.4).
STAGE_ENVIRONMENTS = {('particles', 'light'): 'vulkan1.2', ('particles', 'spawnTraced'): 'vulkan1.2',
                      ('particles', 'systemSimulate'): 'vulkan1.2'}


def shader_directory(backend):
    if backend == 'styled_lighting':
        return ROOT / 'src/native/forward/styled_lighting/shaders'
    if backend == 'probe_batch_test':
        return ROOT / 'tests/forward/probe_batch_shaders'
    if backend == 'probe_batch':
        return ROOT / 'src/native/forward/probe_batch/shaders'
    if backend == 'sun_depth_test':
        return ROOT / 'tests/forward/sun_depth_shaders'
    if backend == 'cluster_test':
        return ROOT / 'tests/forward/cluster_shaders'
    if backend == 'shadow_test':
        return ROOT / 'tests/forward/shadow_shaders'
    if backend == 'probe_test':
        return ROOT / 'tests/forward/probe_shaders'
    if backend == 'style_test':
        return ROOT / 'tests/forward/style_shaders'
    if backend == 'mask_test':
        return ROOT / 'tests/forward/mask_shaders'
    if backend == 'water_ray':
        return ROOT / 'src/native/forward/water/ray_shaders'
    if backend == 'water_test':
        return ROOT / 'tests/forward/water_shaders'
    if backend == 'water':
        return ROOT / 'src/native/forward/water/shaders'
    if backend == 'live_gi':
        return ROOT / 'src/native/forward/ray/gi_shaders'
    if backend == 'live_ray':
        return ROOT / 'src/native/forward/ray/shaders'
    if backend == 'cascades':
        return ROOT / 'src/native/forward/ray/cascade_shaders'
    if backend == 'bake':
        return ROOT / 'src/native/forward/bake/shaders'
    if backend == 'forward_test':
        return ROOT / 'tests/forward/shaders'
    return ROOT / 'src/native' / backend / 'shaders'


def generated_directory(backend):
    source = shader_directory(backend)
    native = ROOT / 'src/native'
    if source.is_relative_to(native):
        return OUTPUT / source.relative_to(native)
    return OUTPUT.parent.parent / source.relative_to(ROOT)


def defines_for(backend, stage, stages):
    """Preprocessor defines and source file of one embedded stage."""
    if stage.endswith('Cube') and stage[:-4] in CUBE_VARIANTS.get(backend, ()):
        defines, source = defines_for(backend, stage[:-4], stages)
        return defines + ['-DNATIVE_PROBE_CUBE=1'], source
    if backend == 'pathtrace' and stage in SOFTWARE_STAGES:
        defines, source = defines_for(backend, SOFTWARE_STAGES[stage], stages)
        return defines + ['-DSOFTWARE_RAY_QUERY=1'], source
    directory = shader_directory(backend)
    if backend in ('shadow_test', 'cluster_test', 'sun_depth_test', 'probe_batch_test'):
        return [], directory / 'query.comp'
    if backend == 'probe_test':
        return (['-DNATIVE_PROBE_CUBE=1'] if stage == 'reflectionCube' else []), directory / 'reflection.comp'
    defines = ['-DTEMPORAL=1'] if stage in ('temporal', 'temporalTransparency', 'confidence') else []
    if backend == 'probe_batch':
        return [], directory / (stage + '.comp')
    if backend == 'water_test':
        return [], directory / (stage + '.comp' if stage in ('query', 'depth') else 'input.' + stage)
    if backend == 'water':
        forward = ROOT / 'src/native/forward/shaders'
        if stage == 'vert': return [], forward / 'forward.vert'
        if stage == 'frag': return ['-DWATER_SURFACE=1'], forward / 'forward.frag'
        if stage == 'overlayVert': return [], forward / 'composite.vert'
        if stage == 'overlayFrag': return [], directory / 'overlay.frag'
        if stage in ('compositeFrag', 'compositeSingle'):
            return ['-DWATER_VOLUME=1'] + (['-DSINGLE_SAMPLE=1'] if stage == 'compositeSingle' else []), forward / 'composite.frag'
        return (['-DSINGLE_SAMPLE=1'] if stage == 'snapshotSingle' else []), directory / 'snapshot.comp'
    if stage in ('sigma', 'sigmaTemporal', 'sharcSigmaTemporal'): defines += ['-DSIGMA_PASS=1']
    if stage in ('sigmaTemporal', 'sharcSigmaTemporal'): defines += ['-DTEMPORAL=1']
    if stage in ('indirectTemporal', 'sharcIndirectTemporal'): defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1']
    if stage == 'sharcIndirectFastTemporal': defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DINDIRECT_FAST_PASS=1']
    if stage in ('indirect', 'sharcIndirect'): defines += ['-DINDIRECT_PASS=1']
    # The wavefront indirect pass's kernels (pathtrace.comp WAVEFRONT_PASS).
    for kernel, name in enumerate(('Start', 'Trace', 'Shade', 'Finish'), 1):
        if stage in ('wavefront' + name + 'Temporal', 'sharcWavefront' + name + 'Temporal'):
            defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=' + str(kernel)]
    if stage in ('wavefrontTailTemporal', 'sharcWavefrontTailTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=6']
    if stage in ('wavefrontShadeDeferTemporal', 'sharcWavefrontShadeDeferTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=3', '-DWAVEFRONT_DEFER_SHADOWS=1']
    # The shade kernels without the paint peel (the trace kernel's unpainted paths).
    if stage in ('wavefrontShadePlainTemporal', 'sharcWavefrontShadePlainTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=3', '-DWAVEFRONT_PLAIN=1']
    if stage in ('wavefrontShadeDeferPlainTemporal', 'sharcWavefrontShadeDeferPlainTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=3', '-DWAVEFRONT_PLAIN=1',
                    '-DWAVEFRONT_DEFER_SHADOWS=1']
    if stage in ('wavefrontSkyTemporal', 'sharcWavefrontSkyTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=8']
    if stage in ('wavefrontShadowTemporal', 'sharcWavefrontShadowTemporal'):
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=7']
    if stage == 'wavefrontArgs': defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=5']
    # The local light queue's kernel: the sampler leaves its shadow ray to the shadow kernel.
    # The paint peel queue's kernel: closest() over the painted paths.
    if stage == 'wavefrontPeelTemporal': defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=10']
    if stage == 'wavefrontLightsTemporal':
        defines += ['-DTEMPORAL=1', '-DINDIRECT_PASS=1', '-DWAVEFRONT_PASS=9', '-DWAVEFRONT_DEFER_SHADOWS=1']
    if stage in ('sheetLighting', 'sharcSheetLighting'): defines += ['-DSHEET_LIGHTING_PASS=1']
    if stage in ('sheetLightingTemporal', 'sharcSheetLightingTemporal'): defines += ['-DTEMPORAL=1', '-DSHEET_LIGHTING_PASS=1']
    if stage == 'frontGuides': defines += ['-DTEMPORAL=1', '-DFRONT_GUIDES_PASS=1']
    if stage in ('psr', 'sharcPsr'): defines += ['-DTEMPORAL=1', '-DPSR_PASS=1']
    if stage in ('psrShade', 'sharcPsrShade'): defines += ['-DTEMPORAL=1', '-DPSR_SHADE_PASS=1']
    if stage == 'regirPresample': defines += ['-DREGIR_PRESAMPLE_PASS=1']
    # OpenXR eye visibility (runtime/xr_resolve.h): a camera ray per eye pixel, lit from the cache.
    if stage == 'sharcXrEye': defines += ['-DXR_EYE_PASS=1']
    if stage == 'volumeUpdate': defines += ['-DVOLUME_UPDATE_PASS=1']
    if stage == 'sparseCompact': defines += ['-DSPARSE_COMPACT_PASS=1']
    if stage == 'sparseArgs': defines += ['-DSPARSE_ARGS_PASS=1']
    # Sheet tiles: the classification of the screen's tiles, and the composition of those without a sheet.
    if stage == 'sheetTiles': defines += ['-DSHEET_TILES_PASS=1']
    # The media in front of the first surface, for the composition stages (rendering.cpp, pathtrace.comp cameraFog).
    if stage == 'cameraFog': defines += ['-DCAMERA_FOG_PASS=1']
    if stage in ('plainComposition', 'plainCompositionTemporal'):
        defines += ['-DTRANSPARENCY_PASS=1', '-DSINGLE_SHEET_PASS=1', '-DPLAIN_TILES_PASS=1']
        if stage == 'plainCompositionTemporal': defines += ['-DTEMPORAL=1']
    # The sheet tiles' front composition: their pixels with one sheet, without the layers' walk and lighting.
    if stage in ('frontComposition', 'frontCompositionTemporal'):
        defines += ['-DTRANSPARENCY_PASS=1', '-DSINGLE_SHEET_PASS=1', '-DSINGLE_FRONT_PASS=1']
        if stage == 'frontCompositionTemporal': defines += ['-DTEMPORAL=1']
    if stage in ('orcaSparse', 'sharcOrcaSparse'): defines += ['-DORCA_SPARSE_PASS=1']
    if stage == 'splitLocalDirect': defines += ['-DTEMPORAL=1', '-DSPLIT_LIGHTING_PASS=1']
    if stage == 'splitRestirInitial': defines += ['-DTEMPORAL=1', '-DSPLIT_LIGHTING_PASS=1', '-DLOCAL_PASS=1', '-DRESTIR_INITIAL=1']
    if stage == 'splitRestirSpatial': defines += ['-DTEMPORAL=1', '-DSPLIT_LIGHTING_PASS=1', '-DLOCAL_PASS=1', '-DRESTIR_SPATIAL=1']
    if 'split' in stage.lower(): defines += ['-DSPLIT_LOCAL_PASS=1']
    if 'local' in stage.lower():
        defines += ['-DLOCAL_PASS=1']
        if 'Temporal' in stage: defines += ['-DTEMPORAL=1']
        if 'Sigma' in stage: defines += ['-DSIGMA_PASS=1']
    if 'Single' in stage or stage.startswith('single'):
        defines += ['-DTRANSPARENCY_PASS=1', '-DSINGLE_SHEET_PASS=1']
        if 'Temporal' in stage: defines += ['-DTEMPORAL=1']
    if stage == 'confidence': defines += ['-DCONFIDENCE_PASS=1']
    if stage in ('transparency', 'temporalTransparency'): defines += ['-DTRANSPARENCY_PASS=1']
    if stage.startswith('sharc') and stage not in ('sharcUpdate', 'sharcResolve'):
        defines += ['-DSHARC_QUERY=1']
    if stage in ('sharcTemporal', 'sharcTemporalTransparency', 'sharcConfidence'):
        defines += ['-DTEMPORAL=1']
    if stage == 'sharcConfidence': defines += ['-DCONFIDENCE_PASS=1']
    if stage in ('sharcTransparency', 'sharcTemporalTransparency'): defines += ['-DTRANSPARENCY_PASS=1']
    if stage == 'sharcUpdate': defines += ['-DSHARC_UPDATE_PASS=1']
    source_stage = 'comp' if defines else stage
    source = directory / (backend + '.' + source_stage)
    if backend == 'styled_lighting':
        source = directory / 'compose.comp'
    if backend == 'style_test':
        source = directory / 'query.comp'
    if backend == 'mask_test':
        source = directory / 'decode.comp'
    if backend == 'water_ray':
        source = ROOT / 'src/native/forward/shaders/forward.frag'
        defines = ['-DWATER_SURFACE=1']
        if stage in ('frag', 'liveDiffuseRay', 'composedDiffuseRay'): defines += ['-DWATER_RAY=1']
        if stage.startswith('composed'): defines += ['-DOPENREMIX_BAKED_DIRECT_LIVE_INDIRECT=1']
        if stage != 'frag': defines += ['-DLIVE_GI=1', '-DRAY_SCENE_SET=3']
    if backend == 'live_gi':
        composed = stage.startswith('composed')
        if composed:
            stage = stage[len('composed'):]
            stage = stage[0].lower() + stage[1:]
        source = ROOT / 'src/native/forward/shaders/forward.frag'
        defines = ['-DLIVE_GI=1'] + (['-DREFLECTION_GUIDES=1'] if stage == 'guides' else [])
        if stage in ('viewModel', 'viewModelEarly'): defines += ['-DVIEWMODEL_PASS=1']
        if stage == 'viewModelEarly': defines += ['-DEARLY_OPAQUE=1']
        if composed: defines += ['-DOPENREMIX_BAKED_DIRECT_LIVE_INDIRECT=1']
    if backend == 'cascades':
        # The ray variants also trace local lights without a shadow map (set 3: the ray scene).
        shadows = stage.startswith('ray')
        if shadows:
            stage = stage[3].lower() + stage[4:]
        if stage in ('frag', 'guides', 'viewModel', 'viewModelEarly'):
            source = ROOT / 'src/native/forward/shaders/forward.frag'
            defines = ['-DLIVE_GI=1', '-DSPLIT_CASCADES=1'] + (['-DREFLECTION_GUIDES=1'] if stage == 'guides' else [])
            if shadows: defines += ['-DRAY_LOCAL_SHADOWS=1', '-DRAY_SCENE_SET=3']
            if stage in ('viewModel', 'viewModelEarly'): defines += ['-DVIEWMODEL_PASS=1']
            if stage == 'viewModelEarly': defines += ['-DEARLY_OPAQUE=1']
        else:
            source = directory / 'cascades.comp'
            defines = ['-DCASCADE_' + stage.upper() + '=1']
    if backend == 'live_ray':
        source = directory / 'screen.comp'
        defines = ['-DRAY_LAUNCH=1'] if stage == 'launch' else []
    if backend == 'bake':
        source = directory / ('transport.comp' if stage in ('parallel', 'radianceParallel', 'visibility', 'aggregate', 'aggregateParallel', 'receiverDirect', 'receiverDirectParallel') else stage + '.comp')
        if stage in ('parallel', 'radianceParallel', 'visibility', 'aggregateParallel', 'receiverDirectParallel'): defines = ['-DPARALLEL_BAKE=1']
        if stage == 'radianceParallel': defines += ['-DRADIANCE_BAKE=1']
        if stage == 'visibility': defines += ['-DCOMPACT_VISIBILITY=1']
        if stage in ('aggregate', 'aggregateParallel', 'receiverDirect', 'receiverDirectParallel'): defines += ['-DAGGREGATE_DIFFUSE=1']
        if stage in ('receiverDirect', 'receiverDirectParallel'): defines += ['-DRECEIVER_DIRECT_ONLY=1']
    if backend == 'forward_test':
        source = directory / ('ray-scene.comp' if stage == 'comp' else stage + '.comp')
    if backend == 'forward':
        source = directory / {
            'vert': 'forward.vert', 'lightmapVert': 'forward.vert', 'frag': 'forward.frag', 'cluster': 'cluster.comp', 'clusterCovered': 'cluster.comp',
            'shadowVert': 'forward.vert', 'shadowFrag': 'forward.frag', 'opaqueDepthFrag': 'depth.frag',
            'localShadowVert': 'forward.vert', 'localShadowFrag': 'forward.frag',
            'depthBatchVert': 'depth-batch.vert', 'depthBatchFrag': 'depth-batch.frag',
            'compositeVert': 'composite.vert', 'compositeFrag': 'composite.frag',
            'compositeSingle': 'composite.frag',
            'ssrFrag': 'forward.frag', 'prepassedFrag': 'forward.frag',
            'inlineFrag': 'forward.frag', 'inlinePrepassedFrag': 'forward.frag',
            'prepassedSsrFrag': 'forward.frag', 'viewModelFrag': 'forward.frag', 'viewModelEarlyFrag': 'forward.frag', 'ssrResolve': 'reflections.comp',
            'ssrResolveSingle': 'reflections.comp', 'ssrReduce': 'reflections.comp',
            'ssrTrace': 'reflections.comp', 'ssrFilter': 'reflections.comp', 'ssrFilterSingle': 'reflections.comp',
            'opaqueCull': 'opaque-visibility.comp', 'opaqueTiles': 'opaque-visibility.comp',
            'opaqueTilesSingle': 'opaque-visibility.comp',
        }[stage]
        if stage == 'clusterCovered': defines = ['-DCOVERED_CLUSTERS=1']
        if stage == 'lightmapVert': defines = ['-DSURFACE_LIGHTMAP=1']
        if stage in ('shadowVert', 'shadowFrag'): defines = ['-DSHADOW_PASS=1']
        if stage in ('localShadowVert', 'localShadowFrag'): defines = ['-DSHADOW_PASS=1', '-DLOCAL_SHADOW_PASS=1']
        if stage == 'compositeSingle': defines = ['-DSINGLE_SAMPLE=1']
        if stage in ('ssrFrag', 'prepassedSsrFrag'): defines = ['-DREFLECTION_GUIDES=1']
        if stage in ('inlineFrag', 'inlinePrepassedFrag'): defines += ['-DINLINE_WORLD_REFLECTIONS=1']
        if stage in ('prepassedFrag', 'prepassedSsrFrag', 'inlinePrepassedFrag'): defines += ['-DPREPASSED_WORLD=1']
        if stage in ('viewModelFrag', 'viewModelEarlyFrag'): defines = ['-DVIEWMODEL_PASS=1']
        if stage == 'viewModelEarlyFrag': defines += ['-DEARLY_OPAQUE=1']
        if stage in ('ssrResolve', 'ssrResolveSingle'): defines = ['-DSSR_RESOLVE=1']
        if stage == 'ssrResolveSingle': defines += ['-DSINGLE_SAMPLE=1']
        if stage == 'ssrReduce': defines = ['-DSSR_REDUCE=1']
        if stage == 'ssrTrace': defines = ['-DSSR_TRACE=1']
        if stage in ('ssrFilter', 'ssrFilterSingle'): defines = ['-DSSR_FILTER=1']
        if stage == 'ssrFilterSingle': defines += ['-DSINGLE_SAMPLE=1']
        if stage.startswith('opaqueTiles'): defines = ['-DREDUCE_DEPTH=1']
        if stage == 'opaqueTilesSingle': defines += ['-DSINGLE_SAMPLE=1']
    if backend == 'postfx' and stage.startswith('blur'):
        # Motion blur (postfx/motion_blur.cpp): one source, a pass per stage;
        # the gather once more for a 32-bit float frame (no upscaler).
        source = directory / 'motion_blur.comp'
        defines += ['-DBLUR_PASS=' + str(min(('blurInfo', 'blurTile', 'blurNeighbour', 'blurGather', 'blurGatherWide').index(stage), 3))]
        if stage == 'blurGatherWide': defines += ['-DWIDE_COLOR=1']
    elif backend == 'postfx' and stage in CONVOLUTION_STAGES:
        # Convolution bloom (postfx/convolution.cpp): one source, a pass per stage.
        source = directory / 'convolution.comp'
        defines += ['-DCONV_PASS=' + str(CONVOLUTION_STAGES.index(stage))]
    elif backend == 'postfx':
        source = directory / 'postfx.comp'
        defines += ['-DPOST_PASS=' + str(stages.index(stage))]
    if stage in ('gbufferVert', 'gbufferFrag', 'depthFrag', 'portalFrag', 'solidFrag', 'prepassFrag', 'testedFrag'):
        source = directory / ('gbuffer.vert' if stage == 'gbufferVert' else 'gbuffer.frag')
        if stage == 'depthFrag': defines += ['-DSTABLE_DEPTH=1']
        # A backdrop portal's fragments (remixapi_InstanceInfoBackdropEXT).
        if stage == 'portalFrag': defines += ['-DBACKDROP_PORTAL=1']
        # The G-buffer's early depth test (recordPrimary): surfaces that never
        # discard, and the depth pre-pass and shading of those that may.
        if stage in ('solidFrag', 'prepassFrag', 'testedFrag'): defines += ['-D' + stage[:-4].upper() + '=1']
    if stage.startswith('halo'):
        # Halo outlines: the raster fragment shader as a silhouette mask, and
        # the fullscreen blur and composite passes.
        defines = ['-D' + {'haloMask': 'HALO_MASK', 'haloVert': 'HALO_VERT', 'haloBlur': 'HALO_BLUR',
                           'haloComposite': 'HALO_COMPOSITE'}[stage] + '=1']
        source = directory / {'haloMask': 'raster.frag', 'haloVert': 'halo.vert'}.get(stage, 'halo.frag')
    if backend == 'raster' and stage.startswith('mask'):
        # Masked overlays: the raster fragment shader as a coverage source
        # limited to another group's coverage, and as an overlay tested
        # against a group's coverage.
        defines = ['-DHALO_MASK=1', '-DMASK_WITHIN=1'] if stage == 'maskWithin' else ['-DMASK_OVERLAY=1']
        source = directory / 'raster.frag'
    if backend == 'raster' and stage.startswith('sprite'):
        # Sprite overlays (remixapi_InstanceInfoSpriteEXT): the raster stages
        # with sprite vertices, frame and sequence blending and soft depth.
        defines = ['-DSPRITE=1']
        source = directory / ('raster.vert' if stage == 'spriteVert' else 'raster.frag')
    if backend == 'raster' and stage == 'linearAdd':
        # REMIXAPI_SPRITE_LINEAR_ADD_EXT (raster/linear_add.cpp), with the
        # halos' fullscreen triangle.
        source = directory / 'linear_add.frag'
    if backend == 'raster' and stage.startswith('infected'):
        # remixapi_MaterialGradientMapEXT / remixapi_InstanceInfoWoundCutEXT
        # (raster/infected.cpp): the raster stages with the gradient
        # composite and the wound cut.
        defines = ['-DINFECTED=1']
        source = directory / ('raster.vert' if stage == 'infectedVert' else 'raster.frag')
    if backend == 'upscale' and stage in ('hdr10', 'hdrUi'):
        # HDR10 presentation and its UI brightness (runtime/hdr_output.cpp).
        source = directory / {'hdr10': 'hdr10.frag', 'hdrUi': 'hdr_ui.frag'}[stage]
    if backend == 'upscale' and stage in ('hostEdgeMask', 'hostEdge'):
        # Host pass edge smoothing (runtime/host_passes.cpp), with the fullscreen triangle.
        source = directory / {'hostEdgeMask': 'host_edge_mask.frag', 'hostEdge': 'host_edge.frag'}[stage]
    if backend == 'upscale' and stage == 'lighting':
        # Lighting traced below the geometry's resolution (upscale/renderer.cpp).
        source = directory / 'lighting_upsample.comp'
    if backend == 'upscale' and stage == 'xrEye':
        # OpenXR eye resolve from the traced center view (runtime/xr_resolve.cpp).
        source = directory / 'xr_eye.frag'
    if backend == 'raster' and stage == 'skyComposite':
        # The NUMOS sky's fullscreen composite (raster/sky.cpp).
        source = directory / 'sky.frag'
    if backend == 'particles' and stage.startswith('system'):
        # Particle systems attached to instances (particles/systems.cpp): one
        # compute source, a pass per stage; the reflections and the draw apart.
        source = directory / {'systemReflect': 'systems_reflect.comp', 'systemVert': 'systems.vert',
                              'systemFrag': 'systems.frag'}.get(stage, 'systems.comp')
        defines = ['-DPASS_' + stage[len('system'):].upper() + '=1']
    elif backend == 'particles' and stage not in ('vert', 'frag'):
        # Particles: one compute source, a pass per stage; the traced stages
        # with ray queries against the scene.
        defines = ['-DPASS_' + {'simulate': 'SIMULATE', 'spawn': 'SPAWN', 'args': 'ARGS', 'light': 'LIGHT',
                                'spawnTraced': 'SPAWN'}[stage] + '=1']
        if stage in ('light', 'spawnTraced'): defines += ['-DTRACED=1']
        source = directory / 'particles.comp'
    if stage == 'sharcResolve': source = directory / 'sharc-resolve.comp'
    if stage == 'vertexAssemble': source = directory / 'vertex-assemble.comp'
    if stage == 'vertexSkin': source = directory / 'vertex-skin.comp'
    if stage == 'vertexWound': source = directory / 'vertex-wound.comp'
    return defines, source


# Devices without ray queries trace the same path tracer stages over CPU-built
# structures (pathtrace/shaders/software_ray_query.glsl): a "software" twin of
# every stage built from pathtrace.comp, which trace::shader() selects.
SOFTWARE_STAGES = {}


def _software_stages():
    namespace, target, stages = BACKENDS['pathtrace']
    traced = [stage for stage in stages if defines_for('pathtrace', stage, stages)[1].name == 'pathtrace.comp']
    SOFTWARE_STAGES.update({'software' + stage[0].upper() + stage[1:]: stage for stage in traced})
    BACKENDS['pathtrace'] = namespace, target, stages + tuple(SOFTWARE_STAGES)


_software_stages()

# What spirv-opt does to a software twin: -O's passes within each function,
# none that inlines. -O itself runs out of IDs and memory with the traversal
# inlined at every query site, and the driver, which inlines them all, takes
# twice as long over glslang's own output (docs/features/software-ray-query.md).
SOFTWARE_PASSES = ['--eliminate-dead-functions', '--private-to-local', '--eliminate-local-single-block',
                   '--eliminate-local-single-store', '--eliminate-dead-code-aggressive', '--scalar-replacement=100',
                   '--convert-local-access-chains', '--eliminate-local-single-block', '--eliminate-local-single-store',
                   '--ssa-rewrite', '--ccp', '--eliminate-dead-code-aggressive', '--eliminate-dead-branches',
                   '--merge-blocks', '--simplify-instructions', '--redundancy-elimination', '--vector-dce',
                   '--eliminate-dead-inserts', '--eliminate-dead-code-aggressive', '--compact-ids']


def depfile_inputs(text):
    """Decode glslang's Make paths before resolving Windows drive letters."""
    dependencies = re.split(r':\s', text, maxsplit=1)[1].replace('\\\n', ' ')
    tokens = re.findall(r'(?:\\[ :#\\]|[^\s])+', dependencies)
    return [re.sub(r'\\([ :#\\])', r'\1', token).replace('$$', '$') for token in tokens]


def glslang(arguments, output):
    """glslangValidator -V, recording the files it read; returns its peak memory."""
    depfile = output.with_suffix('.d')
    peak = stage_cache.run(['glslangValidator', '-V', *arguments, '--depfile', str(depfile), '-o', str(output)],
                           stdout=subprocess.DEVNULL)
    depend(*depfile_inputs(depfile.read_text()))
    return peak


_resolved = {}


def depend(*paths):
    """Record inputs of the generated files; a scratch copy (metal.py's mode variants) is not one.
    Each path is resolved once: every stage names the same headers."""
    resolved = []
    for path in paths:
        known = _resolved.get(path)
        if known is None:
            known = _resolved[path] = Path(path).resolve()
        resolved.append(known)
    with _dependencies_lock:
        DEPENDENCIES.update(str(path) for path in resolved if path.is_relative_to(ROOT))


def word_lines(data):
    """A SPIR-V module (little-endian bytes) as the C array body of its 32-bit words, eight
    to a line ("  0x07230203, 0x..., ...,\\n"): from the bytes' hex, not word by word."""
    words = array.array('I', data)
    if sys.byteorder == 'little':
        words.byteswap()  # Big-endian bytes: each word's hex digits in printing order.
    digits = words.tobytes().hex()
    hexes = ['0x' + digits[i:i + 8] for i in range(0, len(digits), 8)]
    return ''.join('  ' + ', '.join(hexes[i:i + 8]) + ',\n' for i in range(0, len(hexes), 8))


def optimization_runs(backend, optimization):
    """The spirv-opt invocations of an optimization: the path tracer's -O as its segments where
    the passes are known, the first validating the input as -O does; else one. Only the path
    tracer's: its --compact-ids makes the segments' output -O's byte for byte (without it the
    forward and bake stages' ids come out otherwise)."""
    if not SEGMENTED or backend not in OPTIMIZED or '-O' not in optimization:
        return [optimization]
    before = optimization[:optimization.index('-O')]
    after = optimization[optimization.index('-O') + 1:]
    runs = [before + (['--skip-validation'] if i else []) + segment for i, segment in enumerate(O_SEGMENTS)]
    runs[-1] = runs[-1] + after
    return runs


def uncached_stages(stages):
    """The path tracer's lighting stages with a SHARC twin (sharc.cpp lightingStage)."""
    twin = lambda stage: 'sharcQuery' if stage == 'comp' else 'sharc' + stage[0].upper() + stage[1:]
    return {stage for stage in stages if twin(stage) in stages}


def compile_stage(backend, stage, temporary, cache, identity, statistics, pool):
    """SPIR-V of one stage (bytes), compiled and validated; for an optimized
    backend, the optimized module and its XZ stream. The finished stage is
    cached by its unoptimized SPIR-V (stage_cache.py)."""
    _, environment, stages = BACKENDS[backend]
    environment = STAGE_ENVIRONMENTS.get((backend, stage), environment)
    defines, source = defines_for(backend, stage, stages)
    # -Dpathtrace_hardware_shaders=false: the ray-query stages as empty stubs,
    # for builds only run on devices without ray queries (each costs minutes
    # and gigabytes of spirv-opt).
    if os.environ.get('REMIX_PATHTRACE_HARDWARE_SHADERS') == '0' and backend == 'pathtrace' \
            and stage in SOFTWARE_STAGES.values():
        defines = defines + ['-DSOFTWARE_RAY_QUERY=1', '-DHARDWARE_STAGE_STUB=1']
    # -Dpathtrace_uncached_shaders=false: the same stubs for the lighting stages a device with
    # SHARC never runs (PathTracer::Gpu::lightingStage takes their sharc twins there): about 40%
    # of the path tracer's spirv-opt time, for developer builds.
    elif os.environ.get('REMIX_PATHTRACE_UNCACHED_SHADERS') == '0' and backend == 'pathtrace' \
            and stage in uncached_stages(stages):
        defines = defines + ['-DSOFTWARE_RAY_QUERY=1', '-DHARDWARE_STAGE_STUB=1']
    binary = Path(temporary) / (backend + '-' + stage + '.spv')
    started = time.monotonic()
    peak = glslang(['--target-env', environment, *defines, '-I' + str(ROOT/'third_party/nrd/Shaders'),
                    '-I' + str(ROOT/'third_party/sharc/include'), str(source)], binary)
    optimization = None
    # The software twins are optimized within their functions only: with the
    # traversal inlined at each of the megakernel's query sites, spirv-opt -O
    # runs out of IDs and memory.
    software = backend == 'pathtrace' and stage in SOFTWARE_STAGES
    if OPTIMIZE and software:
        optimization = SOFTWARE_PASSES
    if OPTIMIZE and not software and (backend in OPTIMIZED or backend in INLINED or (backend, stage) in INLINED_STAGES):
        if backend == 'pathtrace':
            # Optimize per-function without exhaustive inlining so specialization
            # constants prune dead code before driver inlining and codegen.
            optimization = ['--max-id-bound=268435456', *PATHTRACE_O_PASSES, '--compact-ids']
        else:
            optimization = ['-O']
    recipe = f'{environment} {optimization} {"xz" if backend in OPTIMIZED else "words"}'
    name = stage_cache.key(identity, recipe, binary.read_bytes())
    cached = cache.get(name)
    if cached is not None:
        if backend in OPTIMIZED:
            return lzma.decompress(cached), cached
        return cached
    segments = []
    if optimization:
        runs = optimization_runs(backend, optimization)
        for i, flags in enumerate(runs):
            optimized = binary.with_suffix(f'.opt{i}.spv')
            used = pool.run(2**30 if software else estimate_segment(backend, stage, statistics, i, len(runs)),
                            ['spirv-opt', *flags, '--target-env=' + environment, str(binary), '-o', str(optimized)])
            segments.append(used)
            binary = optimized
    peak = max([peak, *segments, pool.run(256 * 2**20, ['spirv-val', '--target-env', environment, str(binary)])])
    statistics.set(stage, time.monotonic() - started, peak, segments)
    data = binary.read_bytes()
    if backend in OPTIMIZED:
        packed = compress(data)
        cache.put(name, packed)
        return data, packed
    cache.put(name, data)
    return data


def estimate(backend, stage, statistics):
    """Seconds a stage's compile is expected to take, for the order they start in: its last or,
    never measured, the backend's longest."""
    known = statistics.get(stage)
    if known:
        return known[0]
    if not OPTIMIZE:
        return 1.0
    heaviest = statistics.heaviest()
    if heaviest:
        return heaviest[0]
    return 120.0 if backend in OPTIMIZED else 30.0 if backend in INLINED else 1.0


def estimate_segment(backend, stage, statistics, index, count):
    """The peak memory a stage's spirv-opt run `index` (of `count`) is expected to reach: its last
    with a margin or, never measured, the backend's largest for that run (the largest
    path-tracing stages take 10 GB in one)."""
    margin = lambda size: size * 1.15 + 64 * 2**20
    known = statistics.segments(stage)
    if known and len(known) == count:
        return margin(known[index])
    largest = statistics.largest_segments(count)
    if largest:
        return margin(largest[index])
    if backend in OPTIMIZED:
        return 512 * 2**20
    return 3 * 2**30


def compress(data):
    """Deterministic XZ stream (LZMA2, CRC32) that XZ Embedded decodes."""
    return lzma.compress(data, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32,
                         preset=9 | lzma.PRESET_EXTREME)


def decompressed_stages(backend):
    """SPIR-V of every stage from a compressed backend's embedded.h and embedded.bin."""
    directory = generated_directory(backend)

    blob = (directory / 'embedded.bin').read_bytes()
    entries = re.findall(r'\{(\d+)u, (\d+)u, (\d+)u\}, // (\w+)', (directory / 'embedded.h').read_text())
    stages = {}
    for offset, compressed, size, stage in entries:
        data = lzma.decompress(blob[int(offset):int(offset) + int(compressed)])
        if len(data) != int(size):
            raise SystemExit(f'{directory}: {stage} size mismatch')
        stages[stage] = data
    return stages



def compressed_output(backend, stages, results):
    """embedded.h (stage index) and embedded.bin (XZ streams) of a compressed backend."""
    namespace = BACKENDS[backend][0]
    header = ('// Generated by scripts/shaders/generate.py ' + backend + '; do not edit.\n'
              '// SPIR-V optimized with spirv-opt -O, each stage an XZ stream in embedded.bin.\n'
              '#pragma once\n#include <cstddef>\n#include <cstdint>\nnamespace remix::' + namespace + ' {\n'
              'enum class Stage : uint32_t {\n')
    header += ''.join(f'  {stage},\n' for stage in stages) + '  Count\n};\n'
    header += ('struct EmbeddedShader {\n  size_t offset, compressedBytes, bytes;\n};\n'
               'inline constexpr EmbeddedShader embeddedShaders[] = {\n')
    blob = bytearray()
    for stage in stages:
        data, packed = results[stage]
        header += f'  {{{len(blob)}u, {len(packed)}u, {len(data)}u}}, // {stage}\n'
        blob += packed
    header += '};\ninline constexpr const char *stageNames[] = {\n'
    header += ''.join(f'  "{stage}",\n' for stage in stages) + '};\n'
    header += '// embedded.bin (embedded_data.cpp).\nextern const unsigned char embeddedData[];\nextern const size_t embeddedDataBytes;\n}\n'
    return header, bytes(blob)


def write_output(path, content):
    """Writes a generated file only when its content changes: the build restats the generator's
    outputs, so the sources that include an unchanged one are not compiled again."""
    # Text as Path.write_text writes it (the platform's line endings).
    data = content if isinstance(content, bytes) else content.replace('\n', os.linesep).encode()
    try:
        if path.read_bytes() == data:
            return
    except OSError:
        pass
    path.write_bytes(data)


def embedded_data(generator, namespace, blob):
    """embedded_data.cpp: the blob beside it, by #embed (found next to the including file).
    It names the blob's hash: compilers do not list an #embed file among a source's
    dependencies, so the source must change whenever the blob does, or the object keeps
    the old blob while embedded.h indexes the new one (write_output leaves an unchanged
    file alone)."""
    return ('// Generated by scripts/shaders/' + generator + '; do not edit.\n'
            '// embedded.bin SHA-256 ' + hashlib.sha256(blob).hexdigest() + '\n'
            '#include <cstddef>\n'
            '#if defined(__clang__)\n'
            '#pragma clang diagnostic ignored "-Wc23-extensions"\n'
            '#pragma clang diagnostic ignored "-Wc++11-narrowing"\n'
            '#endif\n'
            'namespace remix::' + namespace + ' {\n'
            'extern const unsigned char embeddedData[];\nextern const size_t embeddedDataBytes;\n'
            'const unsigned char embeddedData[] = {\n#embed "embedded.bin"\n};\n'
            'const size_t embeddedDataBytes = sizeof(embeddedData);\n}\n')


def process(backends, jobs=None):
    """Compiles every stage of the backends concurrently, one task per stage: the
    longest first, at most `jobs` at once (none or 0: one per CPU), their processes as many at
    once as memory holds (stage_cache.Pool)."""
    cache = stage_cache.Cache(ROOT)
    identity = stage_cache.tool_identity(['glslangValidator', 'spirv-opt', 'spirv-val'])
    statistics = {b: stage_cache.Statistics(cache, b) for b in backends}
    pool = stage_cache.Pool()
    with tempfile.TemporaryDirectory() as temporary:
        work = []
        for b in backends:
            for stage in BACKENDS[b][2]:
                work.append(((b, stage), functools.partial(compile_stage, b, stage, temporary, cache, identity,
                                                           statistics[b], pool), estimate(b, stage, statistics[b])))
        try:
            tasks = stage_cache.schedule(work, jobs or os.cpu_count() or 1)
        finally:
            for values in statistics.values():
                values.save()
        cache.prune()
        for backend in backends:
            namespace, _, stages = BACKENDS[backend]
            target = generated_directory(backend) / 'embedded.h'
            target.parent.mkdir(parents=True, exist_ok=True)

            if backend in OPTIMIZED:
                header, blob = compressed_output(backend, stages, {s: tasks[backend, s] for s in stages})
                write_output(target, header)
                write_output(target.with_suffix('.bin'), blob)
                write_output(target.with_name('embedded_data.cpp'), embedded_data('generate.py ' + backend, namespace, blob))
                continue
            parts = ['// Generated by scripts/shaders/generate.py ' + backend + '; do not edit.\n'
                     '#pragma once\n#include <cstdint>\nnamespace remix::' + namespace + ' {\n']
            for stage in stages:
                parts += ['inline constexpr uint32_t ' + stage + 'Shader[] = {\n', word_lines(tasks[backend, stage]),
                          '};\n']
            parts.append('}\n')
            write_output(target, ''.join(parts))


def use_tools(record):
    """The pinned tools toolchain.py recorded, ahead of any installed ones."""
    tools = json.loads(Path(record).read_text())
    os.environ['PATH'] = os.pathsep.join(tools['path'] + [os.environ.get('PATH', '')])
    if 'spirv-cross' in tools:
        os.environ['REMIX_SPIRV_CROSS'] = tools['spirv-cross']
    if 'slangc' in tools:
        os.environ['REMIX_SLANGC'] = tools['slangc']


def write_depfile(path, target):
    def escape(name):
        return name.replace('\\', '/').replace(':', '\\:').replace(' ', '\\ ')
    Path(path).write_text(escape(target) + ': ' + ' '.join(escape(d) for d in sorted(DEPENDENCIES)) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    # metal translates the other backends' SPIR-V; 'all' leaves it out (it needs macOS and Xcode).
    parser.add_argument('backend', choices=[*BACKENDS, 'nrd', 'fsr31', 'metal', 'sky', 'all'])
    parser.add_argument('--no-optimize', action='store_true',
                        help='Skip spirv-opt, for iterating on shaders (slower driver compiles)')
    parser.add_argument('--jobs', type=int, help='Maximum concurrent GLSL compilation tasks (0: one per CPU, as many as memory holds)')
    parser.add_argument('--output', type=Path, help='Generated src/native tree (the build\'s); default _work/shaders/src/native')
    parser.add_argument('--tools', type=Path, help='Pinned tools recorded by toolchain.py --output')
    parser.add_argument('--depfile', type=Path, help='Make-style dependencies of the generated files')
    parser.add_argument('--depfile-target', default='', help='The output the depfile names')

    mode = parser.add_mutually_exclusive_group()
    # Only NRD's and FSR 3.1's SPIR-V is committed; the other backends' is generated by the build.
    mode.add_argument('--check', action='store_true', help='nrd, fsr31: compare generated output without modifying files')
    mode.add_argument('--validate', action='store_true', help='nrd, fsr31: validate committed SPIR-V using only spirv-val')
    args = parser.parse_args()
    if args.jobs is not None and args.jobs < 0:
        parser.error('--jobs must not be negative')
    global OUTPUT, OPTIMIZE, SEGMENTED
    OPTIMIZE = not args.no_optimize
    if args.output:
        OUTPUT = args.output.resolve()
    if args.tools:
        use_tools(args.tools)
    try:
        result = subprocess.run(['spirv-opt', '--version'], capture_output=True, text=True)
        version = result.stdout + result.stderr  # SPIRV-Tools prints its version to stderr.
    except OSError:
        version = ''
    SEGMENTED = O_PASSES_REVISION in version
    selected = [*BACKENDS, 'nrd', 'fsr31'] if args.backend == 'all' else [args.backend]
    glsl = [backend for backend in selected if backend in BACKENDS]
    if (args.check or args.validate) and (glsl or 'metal' in selected or 'sky' in selected):
        parser.error('--check and --validate apply to the committed nrd and fsr31 SPIR-V only')
    if glsl:
        process(glsl, args.jobs)

    if 'metal' in selected:
        import metal
        metal.process()
    if 'sky' in selected:
        import sky
        sky.process()
    if args.depfile:
        write_depfile(args.depfile, args.depfile_target)
    for backend in selected:
        if backend in ('nrd', 'fsr31'):
            (nrd if backend == 'nrd' else fsr31).process(args.check, args.validate)


if __name__ == '__main__':
    # metal.py and sky.py import generate: one module, so it sees --output and records dependencies here.
    sys.modules['generate'] = sys.modules[__name__]
    main()
