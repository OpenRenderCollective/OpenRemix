#pragma once
#include "upscale/options.h"
#include <cstdint>
#include <iterator>
#include <string>

namespace remix {
  // SCCR displacement of materials with a height map (RTX Remix's
  // rtx.displacement.*, which are their setting names; ported from Remix
  // Plus, docs/features/sccr-displacement.md). Defaults are Remix Plus's
  // except the mode, off until tested in a game.
  struct DisplacementOptions {
    // 0 off, 3 SCCR. 1 (RTX Remix's RaymarchPOM) marches in linear steps
    // without cones or the curvature correction, for comparison; 2
    // (QuadtreePOM) is SCCR.
    uint32_t mode = 0;
    bool enableDirectLighting = true, enableIndirectLighting = true;
    // Indirect hits march too (expensive); a displaced surface may be a
    // perfect mirror (its reflection then ignores the relief).
    bool enableIndirectHit = false, enablePSR = false;
    float displacementFactor = 1, displacementInFactor = 1, displacementOutFactor = 1;
    uint32_t maxIterations = 64, coneSteps = 16, binarySteps = 5, coneShadowSteps = 8;
    bool enableStepLod = true;
    float stepLodScale = 1;
    bool enableStableFrame = false, enableCurvatureCorrection = true;
    float curvatureScale = 1;
    bool enableWorldUnitDepth = false;
    float referenceWorldUnitsPerUv = 256, zeroPlane = -1, maxWorldUnitDepthScale = 4;
    uint32_t indirectShadowSteps = 2;
    float indirectShadowFootprintScale = 1;
    bool enableDepthOffset = true;
    // Degrees added round the light for the relief's own shadows (0: as sharp
    // as the light), for the look: no light is that much larger there.
    float shadowSoftness = 0;
    // 3 (any but 0): the normal map projected onto the relief's steep sides,
    // on the G-buffer's surfaces (Remix Plus's number; 1 and 2 were never used).
    uint32_t wallProjection = 0;
    // Layer 1 fades to a flat surface while the parallax it can show falls
    // from start to end, in output pixels (off unless start > end).
    float distanceFadeStartPixels = 0, distanceFadeEndPixels = 7;
    // rtx.displacement.coneMap.*: cone maps derived from height maps on the
    // CPU (scene/relief_maps.h). quality 0 full, 1 coarse cones only.
    struct ConeMap {
      bool enable = true;
      uint32_t quality = 0, maxResolution = 4096, nearRadius = 2, rayStepsPerCandidate = 4;
      bool enableDiskCache = true;
      std::string cachePath; // empty: <configuration folder>/cache/relief_cones
      uint32_t cacheMaxMB = 1024;
      // Remix Plus's switch for the cones of replacement textures. Every
      // height map gets cones here: read, and without effect.
      bool replacementTextures = false;
      // Edits of the height maps, for the look (scene/relief_edges.h). Angles
      // in degrees of the relief as drawn, heights in the map's 0..1.
      bool softenSteepEdges = false;
      float softenMaxAngle = 35, softenMinHeight = 0, softenCurve = .7f, softenCut = 0;
      bool smoothWallFaces = false;
      float smoothWallAngle = 12;
      uint32_t smoothWallRadius = 8;
      // The world size of one texture repeat the angles count with, with
      // world-unit depth (0: referenceWorldUnitsPerUv).
      float worldUnitsPerUv = 0;
      bool operator==(const ConeMap &) const = default;
    } coneMap;
    // rtx.displacement.shell.*: layer 2, the march through prisms between a
    // static mesh and an inner copy of it (scene/relief_shell.h).
    struct Shell {
      bool enable = false;
      float maxDistance = 2000;
      uint32_t maxPrisms = 32, maxSteps = 128;
      bool foldGuard = true, shadows = true;
      uint32_t maxShadowPrisms = 4;
      float weldEpsilon = 0;
      uint32_t maxMB = 128, buildTrianglesPerFrame = 500000;
      // The relief fades to nothing towards the mesh's borders (open edges, and
      // edges no single neighbour carries on), over this many times its depth, so
      // a ray under the surface cannot leave there and see through the gap to
      // the next mesh. 0: borders stay open.
      float borderFade = 1;
      // Under grazingAngle (degrees) above the surface the steps rise to
      // grazingMaxSteps (0, or at most maxSteps: no more than maxSteps).
      uint32_t grazingMaxSteps = 0;
      float grazingAngle = 20;
      // Handed to layer 1: relief under minDepthPixels pixels deep; triangles
      // where layer 1 stays within flatSkipMaxErrorPixels of the shell (0
      // off), with the shell's shadows and its direction there; meshes whose
      // texture the shell stretches by more than distortionLimit (up to 1:
      // off), seen from more than distortionKeepAngle above the surface.
      float minDepthPixels = 1;
      float flatSkipMaxErrorPixels = 0;
      bool flatSkipShadows = true, flatSkipShellFrame = true;
      float distortionLimit = 0, distortionKeepAngle = 20;
      // The shell takes enableWorldUnitDepth as it is, and each triangle's
      // own depth without it; false: always world-unit depth.
      bool followWorldUnitDepth = false;
      bool operator==(const Shell &) const = default;
    } shell;
    bool on() const { return mode != 0; }
    // Shell tracing runs: SCCR with a reference density for its depth.
    bool shellActive() const { return mode >= 2 && shell.enable && referenceWorldUnitsPerUv > 0; }
    // World-unit depth is in effect for layer 1.
    bool worldUnitDepth() const {
      return referenceWorldUnitsPerUv > 0 && (enableWorldUnitDepth || (shellActive() && !shell.followWorldUnitDepth));
    }
    // What the relief's depth is multiplied with on a surface of
    // coneMap.worldUnitsPerUv, for the angles of the height map edits.
    float editDepthScale() const {
      float scale = displacementFactor;
      if (worldUnitDepth() && coneMap.worldUnitsPerUv > 0) {
        const float most = maxWorldUnitDepthScale > 1 ? maxWorldUnitDepthScale : 1,
                    ratio = referenceWorldUnitsPerUv / coneMap.worldUnitsPerUv;
        scale *= ratio < 1 / most ? 1 / most : ratio > most ? most : ratio;
      }
      return scale;
    }
    bool operator==(const DisplacementOptions &) const = default;
  };
  // The march budgets of each quality level (Remix Plus's SccrShellManager
  // levels: High is the default). The hand-off distance is in units of
  // referenceWorldUnitsPerUv (2000 world units at 256). Max is Medium's march
  // with few shell steps, more of them along surfaces, and every optional part
  // of SCCR on (applyDisplacementQuality).
  struct DisplacementQuality {
    const char *name;
    uint32_t shellSteps, shellPrisms, shellShadowPrisms, coneSteps, binarySteps, coneShadowSteps,
        indirectShadowSteps;
    float handOffReferenceUvs, stepLodScale;
  };
  inline constexpr DisplacementQuality displacementQualities[] = {{"High", 128, 32, 4, 16, 5, 8, 2, 7.8125f, 1.f},
                                                                  {"Medium", 96, 24, 3, 12, 4, 6, 1, 5.859375f, .75f},
                                                                  {"Low", 64, 16, 2, 8, 3, 4, 1, 3.90625f, .5f},
                                                                  {"Max", 32, 24, 3, 12, 4, 6, 1, 13.671875f, .75f}};
  inline constexpr uint32_t displacementQualityMax = 3;
  inline void applyDisplacementQuality(DisplacementOptions &o, uint32_t level) {
    if (level >= std::size(displacementQualities))
      return;
    const auto &q = displacementQualities[level];
    o.shell.maxSteps = q.shellSteps;
    o.shell.maxPrisms = q.shellPrisms;
    o.shell.maxShadowPrisms = q.shellShadowPrisms;
    o.shell.maxDistance = q.handOffReferenceUvs * o.referenceWorldUnitsPerUv;
    o.coneSteps = q.coneSteps;
    o.binarySteps = q.binarySteps;
    o.coneShadowSteps = q.coneShadowSteps;
    o.indirectShadowSteps = q.indirectShadowSteps;
    o.stepLodScale = q.stepLodScale;
    // The optional parts: all on for Max, at their defaults (off) for the
    // others, with shell tracing and the stable frame that Max turns on.
    // World-unit depth and the distance fade's end stay as they are there.
    const bool max = level == displacementQualityMax;
    const DisplacementOptions plain;
    o.shell.grazingMaxSteps = max ? 128 : plain.shell.grazingMaxSteps;
    o.shell.flatSkipMaxErrorPixels = max ? 1 : plain.shell.flatSkipMaxErrorPixels;
    o.shell.distortionLimit = max ? 1.2f : plain.shell.distortionLimit;
    o.shell.minDepthPixels = max ? 8 : plain.shell.minDepthPixels;
    o.shell.followWorldUnitDepth = max;
    o.coneMap.replacementTextures = max;
    o.coneMap.softenSteepEdges = max;
    o.coneMap.smoothWallFaces = max;
    o.shadowSoftness = max ? 3 : plain.shadowSoftness;
    o.distanceFadeStartPixels = plain.distanceFadeStartPixels;
    o.wallProjection = max ? 3 : plain.wallProjection;
    o.shell.enable = max;
    o.enableStableFrame = max;
    if (!max)
      return;
    o.shell.grazingAngle = plain.shell.grazingAngle;
    o.shell.distortionKeepAngle = 0;
    o.shell.flatSkipShadows = o.shell.flatSkipShellFrame = true;
    o.coneMap.softenMaxAngle = plain.coneMap.softenMaxAngle;
    o.coneMap.softenMinHeight = plain.coneMap.softenMinHeight;
    o.coneMap.softenCurve = .6f;
    o.coneMap.softenCut = plain.coneMap.softenCut;
    o.coneMap.smoothWallAngle = plain.coneMap.smoothWallAngle;
    o.coneMap.smoothWallRadius = 4;
    o.enableWorldUnitDepth = false;
  }
  // The level the budgets and optional parts match, or
  // std::size(displacementQualities): Custom. Shell tracing and the stable
  // frame count for Max alone: both may be ticked on beside the others.
  inline uint32_t displacementQuality(const DisplacementOptions &o) {
    uint32_t level = 0;
    for (; level < std::size(displacementQualities); ++level) {
      auto same = o;
      applyDisplacementQuality(same, level);
      if (level != displacementQualityMax) {
        same.shell.enable = o.shell.enable;
        same.enableStableFrame = o.enableStableFrame;
      }
      if (same == o)
        break;
    }
    return level;
  }
  struct TraceOptions {
    uint32_t samples = 1, bounces = 16;
    bool russianRoulette = true;
    uint32_t rouletteMinBounces = 1;
    bool accumulate = false, forceRebuild = false;
    bool denoiser = true, taa = true, validation = false;
    upscale::Mode upscaler = upscale::Mode::Dlss;
    bool dlssRayReconstruction = true;
    // Ray Reconstruction's model: 0 transformer (DLSS 310.9.1, preset E), 1 CNN
    // (DLSS 310.2.1, preset C; about half the cost on Turing). With the
    // override, dlssRayReconstructionPreset (NGX's 1-6, A-F) instead; a preset
    // of the other model's library is replaced by the model's own.
    uint32_t dlssRayReconstructionModel = 0;
    bool dlssRayReconstructionPresetOverride = false;
    uint32_t dlssRayReconstructionPreset = 5;
    uint32_t dlssQuality = 3;
    bool prism = true; // prism tonemapping (scene/display.h), else clipped
    // The primaries prism's curve runs in: 0 OpenRemix's own, 1 BT.709.
    uint32_t prismPrimaries = 0;
    bool autoExposure = true, bloom = true;
    float exposure = .98f, autoExposureTarget = .2f, autoExposureSpeed = 2;
    float autoExposureCentre = .75f, autoExposureMinEv = -16.3f, autoExposureMaxEv = 3.1f;
    float bloomIntensity = .01f, bloomRadius = .85f;
    // Per-channel contrast before the tonemapper, pivoting on middle grey:
    // c = (c / .18)^contrastAmount * .18 after exposure.
    bool contrast = false;
    float contrastAmount = 1.15f;
    // Where camera rays find nothing and no sky or dome is drawn: this display
    // colour (0..1, as it shows on screen) at any exposure, the meter leaving
    // those pixels out. A 2D-style screen's flat background (a title screen's
    // white) that the scene's exposure would otherwise turn grey. Off: the
    // dark blue clear, exposed like the scene.
    bool backdrop = false;
    float backdropColor[3] = {1, 1, 1};
    // Lens chromatic aberration (postfx::Options): the red and blue channels'
    // displacement at the image's left and right edges, a fraction of its width.
    bool chromaticAberration = false;
    float chromaticAberrationAmount = .002f;
    // Convolution bloom (postfx::ConvolutionOptions; docs/features/convolution-bloom.md):
    // glare from an aperture's diffraction pattern, convolved over the frame
    // by FFT. Independent of the pyramid bloom above; the two stack.
    bool convolutionBloom = false;
    float convolutionBlend = .1f, convolutionThreshold = 0, convolutionKnee = .5f, convolutionLimit = 0;
    float convolutionSize = 1, convolutionContrast = 1;
    uint32_t convolutionQuality = 0; // 0: a 512 grid, 1: 1024, 2: 2048
    uint32_t convolutionBlades = 6;
    float convolutionRoundness = .1f, convolutionRotation = 15;
    uint32_t convolutionVanes = 0;
    float convolutionVaneWidth = .02f, convolutionDust = 0;
    uint32_t convolutionSeed = 1;
    float convolutionDispersion = 1;
    uint32_t convolutionSteps = 32;
    std::string convolutionKernelPath; // empty: the procedural aperture
    bool convolutionKernelIsAperture = true;
    // The NUMOS sky stays out of the glare, except its sun's disc.
    bool convolutionSkyMask = false;
    // Motion blur (postfx/motion_blur.h; docs/features/motion-blur.md): the
    // finished frame drawn out along its motion vectors, before exposure and
    // bloom. Shutter: the exposure as a fraction of the frame's interval (0.5:
    // a 180 degree shutter). Samples: taps to each side at most. ViewModelOnly:
    // only view models blur (a weapon's swing and recoil), by their motion on
    // screen; the world stays sharp however the camera turns.
    bool motionBlur = false;
    float motionBlurShutter = .5f;
    uint32_t motionBlurSamples = 12;
    bool motionBlurViewModelOnly = false;
    uint32_t fsrQuality = 3;
    // Lighting below the geometry's resolution: the G-buffer is rasterized at
    // the render resolution as well, the frame is traced and denoised at
    // 1/lightingScale of it on each axis, and each render pixel takes the lit
    // pixels of its own surface around it with its own albedo
    // (upscale/shaders/lighting_upsample.comp) before the upscaler. 1: off.
    // Needs raster primary visibility and an upscaler other than Ray
    // Reconstruction (native AA included).
    uint32_t lightingScale = 1;
    // Frames the upsampled light is averaged over at the geometry's resolution
    // (0 or 1: none). Steadies what the few lit pixels flicker by, far away most.
    uint32_t lightingScaleFrames = 8;
    uint32_t lightingScaleDebug = 0; // 1: pixels without a lit pixel of their surface, 2: no albedo exchange, 3: the lighting jitters on its own, 4: motion against the tracer's, 5: the lighting's G-buffer rasterized, not taken from the geometry's
    float fsrSharpness = 0.f;
    // XeSS's seven presets (upscale::xessRenderSize); 5: performance.
    uint32_t xessQuality = 5;
    bool sigma = true;
    bool blueNoiseShadows = true;
    bool blueNoiseLocalLights = true;
    // Blue-noise directions for a path's first bounce and its sky rays
    // (skySamples): neighbouring pixels and frames probe the hemisphere
    // evenly, so the denoiser averages spread samples instead of clumps.
    bool blueNoiseSky = true;
    bool localLights = true, localDenoiser = true;
    bool torchLights = true, emissiveLights = true;
    // Emissive triangles of one surface a light-tree leaf holds at most (1: a
    // leaf per triangle). Sampling picks a leaf, then one of its triangles by
    // power: each keeps its own shape and color, and the tree to build and
    // descend is that many times smaller.
    uint32_t emissiveClusterSize = 16;
    // The light tree selects lights by power to this exponent (1: by power).
    // Below 1 dim lights draw more samples, bright ones fewer (RTXPT uses
    // 0.8); radiance and PDFs are unchanged, only where samples go.
    float lightPowerExponent = 1;
    // Secondary rays start this many units in the last place of each
    // coordinate off the surface (RT Gems ch. 6): about 0.03 units at 16384
    // from the origin. Larger starts rays inside thin layered geometry (a
    // collar pressed on a neck at 256) and blackens them; too small shows
    // acne (at 4, map geometry flickered in GMod).
    float rayOffset = 16;
    // Secondary rays pass what lies within this many meters of where they
    // start (0: off). Models authored for raster lighting press surfaces a
    // hair apart (a collar's inside on a neck, folds in a face) that it never
    // occluded; traced, those gaps shade as dark contact shadow.
    float contactGap = 0;
    // The shadow terminator, as dxvk-remix (rtx.shadowTerminator.*): light
    // sampling's diffuse lobe softened within a few degrees of the triangle's
    // horizon (brdf.glsl terminatorSoften), and shadow rays leaving
    // smooth-shaded triangles from where their vertex normals put the smooth
    // surface (Hanika 2021; scene.glsl terminatorLift), where sampled light
    // also ends at the smooth surface's horizon instead of the triangle's: at
    // most shadowTerminatorMaxLength meters, faded out on triangles whose
    // doubled area grows to shadowTerminatorMaxArea square meters (see sceneScale).
    bool shadowTerminatorSoften = true, shadowTerminatorLift = true;
    float shadowTerminatorMaxArea = .05f, shadowTerminatorMaxLength = .02f;
    // Smooth PBR surfaces (roughness below this; 0 off, at most 0.45, under
    // the radiance cache's 0.5) reflect emissive surfaces through their
    // sampled paths instead of light sampling (brdf.glsl pathEmissiveSpecular).
    float emissiveSpecularRoughness = .3f;
    uint32_t emissiveCandidates = 1;
    // At most this many emissive candidates per pixel across its local light
    // samples (0: no limit): with many samples (16), each sample gets
    // budget / samples of emissiveCandidates, at least one. Each candidate is
    // a light-tree walk, the main cost of local light at high sample counts.
    uint32_t emissiveCandidateBudget = 16;
    // RIS candidates in sets of more than four sphere lights without emissive
    // surfaces (1: plain BVH sampling). Candidates compare unshadowed
    // contributions, cone shaping included, before the one shadow ray.
    uint32_t sphereCandidates = 1;
    bool adaptiveLocalSampling = false;
    bool stabilizeEmissiveLighting = false, emissiveSolidAngleSampling = false;
    bool freezeEmissiveRadiance = false; // diagnostic: casting only
    uint32_t separateLocalLighting = 3;  // combined, shared rays, per-family rays, combined separate pass
    uint32_t localSamples = 1;
    float localIntensity = 1, localRange = 16;
    // softSphereLights: a sphere light lights a surface as a raster game's
    // point light does, its radiance times pi r^2 / (d^2 + r^2) (the cosine
    // over the part of it above the surface), not the solid angle it fills:
    // the same far away, but no flat, hard-edged disc where its sphere sinks
    // into a wall. A game whose lights are points given a size (Unity's
    // 1 / (1 + 25 d^2 / range^2) is this with r = range / 5) wants it.
    bool softSphereLights = false;
    // playerModelShadows: the player's own body (THIRD_PERSON_PLAYER_MODEL /
    // _BODY instances, Draw::reflectionOnly) also casts shadows: shadow and
    // light-visibility rays include it (dxvk-remix's
    // rtx.playerModel.enablePrimaryShadows). The camera still does not see it,
    // nor do the rays of a view model's path (the hand is inside the body). A
    // light the player carries is inside it too: the host marks that light
    // (remixapi_LightInfo::ignoreFirstPersonPlayerShadow), and the body does
    // not shadow it.
    bool playerModelShadows = true;
    float localDirectClamp = 0, indirectClamp = 0;
    // The two clamps in multiples of middle grey at the current exposure
    // (the radiance that displays as 0.18): one setting works across games'
    // light units and scene brightness. Off: linear scene luminance.
    bool relativeClamps = false;
    bool localFireflyFilter = true;
    bool localGuiding = true;
    // Visibility-guiding cell size in meters (see sceneScale).
    float localGuideCellSize = 2;
    // Local-light (torch) REBLUR: anti-lag variance scale and sensitivity
    // (NRD ReblurAntilagSettings; lower values react sooner) and history cap.
    float localAntilagSigma = 2, localAntilagSensitivity = 3;
    uint32_t localHistoryFrames = 16;
    // Drop local-light history where moved lights or moved occluders (a closing
    // door; ReSTIR history samples re-tested) changed the light.
    bool localHistoryConfidence = true;
    // Where a moving object's shadow just arrived or left (the denoiser
    // restarted the pixel), the share of the light distance the local
    // denoiser is told, rising to all of it over eight frames: lower keeps
    // the moving shadow sharper and grainier, higher smoother and paler.
    float movingShadowBlur = .125f;
    // Trace an indirect continuation path from each transparent sheet (glass,
    // blended surfaces). Off: a non-PBR sheet takes the denoised indirect light
    // of the surface behind it (much cheaper; transparent layers cost about a
    // third). PBR sheets (water) always trace: their reflections need it.
    bool translucentIndirect = false;
    // Shadow, light-visibility and bounce rays ignore blended layers (glass,
    // sprites): no transmission through them and no candidate alpha tests.
    // Camera and transparency rays still see them.
    bool skipBlendedSecondaryRays = true;
    // Once a configuration's pipelines are requested, the other
    // configurations' temporal lighting pipelines (ray reconstruction or not,
    // SIGMA, split local lighting, ReSTIR) compile on idle compiler workers,
    // so switching those settings finds them ready (Gpu::prewarmTemporalConfigurations).
    bool precompileConfigurations = true;
    // View models (REMIXAPI_CAMERA_TYPE_VIEW_MODEL instances): path-traced in
    // the world camera's view instead of rasterized with their own camera
    // (NativeResources::applyViewModel). The camera sees them in front of
    // everything; every other ray but those of paths that start on them
    // passes them (no shadows on the world, the player's light through them,
    // not in mirrors). viewModelScale shrinks them toward the eye (the same
    // image, nearer) so their own rays start inside the player's space and
    // not in a wall they reach into.
    bool viewModel = true;
    float viewModelScale = .5f;
    // Primary surface replacement: with raster primary visibility and a
    // denoiser, the surface a mirror (smooth metal or smooth black) reflects
    // replaces it as the pixel's primary surface, so it gets primary-quality
    // lighting and denoising at its mirrored position.
    bool primarySurfaceReplacement = true;
    // Stochastic primary surface replacement for translucent glass, water and
    // alpha-blended surfaces (after dxvk-remix PSTR/PSRR): each pixel selects
    // reflection, transmission (or water fog) with blue noise and resolves to
    // one opaque or sky primary surface, skipping sheet lighting and multi-layer
    // passes. Needs raster primary visibility and a denoiser.
    bool translucentPsr = true;
    // Without traced sheet indirect: PBR sheets (water) also sample local
    // lights at their own surface. Off: sun and sky only there (local light
    // still reaches them through their reflection paths).
    bool sheetLocalLights = true;
    // Layers behind the front translucent layer of a pixel take its light
    // (per unit material factor) instead of their own light samples and
    // paths: one lit layer per pixel, however many it passes. Off: every
    // layer is lit (PBR layers, or all with translucentIndirect).
    bool layerReuse = true;
    // A translucent layer's paths end at their first hit: the radiance
    // cache's light there (whatever the path's width), else the hit's direct
    // light. Off: they continue like an opaque surface's paths.
    bool shortSheetPaths = true;
    // Exclude local lights outside the shading point's potentially visible
    // clusters (remixapi_SetVisibilityPartitionEXT), when a partition is set.
    // ReSTIR DI for primary local lighting (implies separateLocalLighting 3):
    // per-pixel reservoirs of light samples, resampled from the light tree,
    // reused across frames and neighbors, occluded samples discarded.
    bool restir = false;
    // Presampled light pools per world cell (ReGIR): bounce vertices, the
    // SHARC update and ReSTIR's initial candidates take a light from their
    // cell's pool instead of descending the light tree per sample.
    bool regir = true;
    float regirCellSize = 1.05f; // meters (see sceneScale)
    // ORCA: a radiance cache rebuilt every frame from sparse full paths (one
    // per orcaTile x orcaTile pixels); other pixels read their first bounce
    // from it. No history: indirect light follows lighting changes at once.
    // Sparse rendering (after dxvk-remix's rtx.sparseRendering): each frame
    // lights only a blue-noise selection of the pixels, at 1 / rate times
    // their radiance, and DLSS Ray Reconstruction rebuilds the rest; guides,
    // emission, sky and transparent layers stay dense. Needs DLSS Ray
    // Reconstruction; off with ReSTIR, a separate local-lighting pass,
    // accumulation and debug views.
    // The rate (selected share of the pixels) is sparseSamplingRate as is,
    // or with sparseAdaptiveRate that rate at the reference render resolution
    // (2227x1238, 4K output with DLSS Auto) scaled by (reference pixels /
    // render pixels) ^ sparseResolutionExponent: lower render resolutions
    // leave Ray Reconstruction less to work with and take a higher rate.
    // sparseQuality then moves the scaled rate, in log space, towards 1/16
    // (0) or 1 (1); 0.5 leaves it. Above sparseMaxRate sparse rendering is
    // off: the gain no longer pays for the loss.
    bool sparseRendering = false, sparseAdaptiveRate = true;
    float sparseSamplingRate = .1f, sparseResolutionExponent = .91f;
    float sparseQuality = .3f, sparseMaxRate = .75f;
    // Sheet tiles (sheet_tiles.cpp): the sheet lighting and sheet composition
    // passes launch over the 8x8 tiles that have a translucent sheet in front,
    // and the composition of the other tiles is a stage without the sheets'
    // code. The same image; off, every pass launches over the screen.
    bool sheetTiles = true;
    // Sheet resolve: with raster primary
    // visibility, the front guides pass walks each pixel's sheets once and
    // leaves the surface behind them (80 bytes a lighting pixel), so the
    // split primary's and the wavefront start's lean launches light it. Off:
    // those pixels are the traced launches', as before.
    bool sheetResolve = true;
    // Sheet path queue: with the wavefront indirect pass, a front sheet's
    // path (a PBR sheet's reflection: water) runs through its kernels, in a
    // turn of their own before the sheet lighting pass, which then samples
    // only the sheet's own light. Off: that pass traces the path itself.
    bool sheetPathQueue = true;
    // Volumetrics (volume.cpp, volume.glsl): a participating medium lit by
    // every light. Its density is the game's fog (remixapi_SetFogState), or
    // with volumetricOverride the one given here: volumetricDistance is how
    // far one sees through it (meters; 5% of the light is left there) and
    // volumetricColor what it scatters. volumetricHeightFalloff > 0 thins
    // either above volumetricBaseHeight along volumetricUpAxis (0 X, 1 Y,
    // 2 Z, 3 Auto: Y or Z from the camera; the NUMOS sky follows it too):
    // the height, in meters, over which the density falls to 37%.
    // volumetricScattering scales the scattered light; the medium fills at
    // most the first volumetricMaxDistance meters of a camera ray.
    bool volumetrics = false, volumetricOverride = true;
    // The light the media scatter towards the camera (the traced medium, raster
    // fog's glow, light shafts) at half resolution, one pixel of each 2x2
    // block (another each frame), brought up by depth; raster fog's own colour
    // by depth stays exact per pixel. (Vulkan's camera fog pass.)
    bool volumetricHalfResolution = true;
    float volumetricDistance = 2000, volumetricColor[3] = {1, 1, 1};
    float volumetricHeightFalloff = 0, volumetricBaseHeight = 0;
    uint32_t volumetricUpAxis = 3;
    float volumetricScattering = 1, volumetricMaxDistance = 250;
    // volumetricRaster: the medium is no traced medium but the game's fog as
    // a raster game draws it (volume_policy.h rasterFog): each pixel blended
    // towards the fog colour by its view depth, the sky left clear, plus the
    // shadowed glow of local lights in it (volumetricScattering and the
    // source shares scale it). No grids, no history, no march through cells;
    // the fog colour itself is unlit, so volumetricRasterBrightness gives the
    // (display-referred) colour its radiance. volumetricFogDensityScale
    // scales the game's exponential fog density for the traced medium (and the
    // glow): a density tuned for raster fog reads far thicker as a lit medium.
    // The glow: the volumetricRasterLights lights that send the most into
    // view each get a cube of volumetricRasterShadowSize^2 texels a face, the
    // distance to the first opaque surface, traced anew every frame; each
    // camera ray crossing a light's reach takes volumetricRasterSteps samples
    // of it against that cube. The next volumetricRasterSoftLights get coarse
    // cubes (volumetricRasterSoftSize, volumetricRasterSoftSteps samples);
    // lights past those (128 in all at most) have no glow. Emissive surfaces
    // glow as clusters of a 2 m world grid, competing with the sphere lights
    // for the cubes. The sun's glow: volumetricRasterSunSize^2 texels of a
    // map volumetricRasterSunExtent meters to each side of the eye across the
    // sun, traced every frame; camera rays take volumetricRasterSunSteps
    // samples of it. The sky's: five maps of volumetricRasterSkySize^2 texels,
    // as far across, one for each of five equal parts of the sky above the
    // horizon, sampled with the sun's.
    bool volumetricRaster = false;
    float volumetricRasterBrightness = 1, volumetricFogDensityScale = 1;
    uint32_t volumetricRasterLights = 16, volumetricRasterShadowSize = 64, volumetricRasterSteps = 12;
    uint32_t volumetricRasterSoftLights = 48, volumetricRasterSoftSize = 16, volumetricRasterSoftSteps = 4;
    uint32_t volumetricRasterSunSize = 512, volumetricRasterSunSteps = 16, volumetricRasterSkySize = 128;
    float volumetricRasterSunExtent = 64;
    // Which sources glow in raster fog (their volumetric*Scale applies on
    // top): the game's lights, emissive surfaces, the sun, the sky. With
    // volumetricRasterClearSky the sky is left clear of the sun's and the
    // sky's glow too, as of the fog colour (a light's halo still shows).
    bool volumetricRasterGlowLights = true, volumetricRasterGlowEmissive = true;
    bool volumetricRasterGlowSun = true, volumetricRasterGlowSky = true, volumetricRasterClearSky = false;
    // The glow's samples move along camera rays every frame, so the upscaler's
    // history averages them (a few samples read as many); off, each pixel keeps
    // the same offsets, a fixed pattern that never trails.
    bool volumetricRasterTemporal = true;
    // The lights' samples a camera ray takes in all, shared out by how much
    // each light sends along it unshadowed (at most a light's own
    // volumetricRasterSteps or volumetricRasterSoftSteps); a light whose
    // share is under one sample is taken at random that often, weighted to
    // match. 0: every light the ray crosses takes all of its own.
    uint32_t volumetricRasterBudget = 32;
    // Raster fog's density varied by drifting world-space noise (pathtrace.comp
    // rasterFogDensity): volumetricRasterNoise its strength (0: uniform fog),
    // volumetricRasterNoiseScale meters across its largest cells, blown
    // volumetricRasterNoiseSpeed meters a second towards heading
    // volumetricRasterNoiseDirection (degrees, across the up axis). It reaches
    // volumetricRasterNoiseDistance meters along a camera ray (past that the
    // fog is even: far noise only shimmers); the fog colour takes
    // volumetricRasterNoiseSteps samples of it. The sun's glow takes noise of
    // its own size, volumetricRasterNoiseSunScale meters (0: the fog's).
    // volumetricRasterNoiseOctaves octaves (1 to 6; those under two pixels
    // across are left out). volumetricRasterNoiseWarp: how far a coarser
    // field bends the noise, in its largest cells (0: none), the field
    // drifting volumetricRasterNoiseWarpSpeed meters a second along the up
    // axis, so the fog's shapes change as they drift.
    float volumetricRasterNoiseSunScale = 2;
    uint32_t volumetricRasterNoiseOctaves = 5;
    float volumetricRasterNoiseWarp = 2, volumetricRasterNoiseWarpSpeed = .34f;
    float volumetricRasterNoise = 1, volumetricRasterNoiseScale = .8f, volumetricRasterNoiseSpeed = .27f;
    float volumetricRasterNoiseDirection = 139, volumetricRasterNoiseDistance = 7;
    uint32_t volumetricRasterNoiseSteps = 8;
    // Each source's share of the scattered light, on top of a light's own
    // volumetricRadianceScale: the sun, lights (sphere, rect, disk, cylinder),
    // emissive surfaces, the sky.
    float volumetricSunScale = 1, volumetricLightScale = 1, volumetricEmissiveScale = 1, volumetricSkyScale = 1;
    // The cells also take the light the surfaces around them reflect: one
    // more ray a sample, to a surface whose own light is read from the cells
    // (every bounce, over the frames). 0: the sun, the sky and the local
    // lights alone.
    bool volumetricIndirect = true;
    // The scattered light is held in volumetricLevels nested grids of
    // volumetricCells^3 cells around the camera, the first of
    // volumetricCellSize meters and each next one twice as coarse. A cell is
    // relit every volumetricUpdateInterval frames and keeps the mean of its
    // last volumetricHistory samples; a camera ray takes volumetricSteps
    // samples of the grids.
    float volumetricCellSize = .2f;
    uint32_t volumetricCells = 64, volumetricLevels = 4;
    uint32_t volumetricUpdateInterval = 2, volumetricHistory = 4, volumetricSteps = 20;
    bool orca = false;
    uint32_t orcaTile = 4;
    float orcaCellSize = .0625f; // smallest voxel, meters; levels grow by 4x
    uint32_t orcaLevels = 6, orcaMinSamples = 4;
    // A voxel whose mean has a larger relative standard error than this is
    // passed over for the next larger one (then SHARC, then tracing on):
    // a few disagreeing samples flash as a patch. 0 accepts any voxel.
    float orcaMaxError = .3f;
    // Denoiser history of surfaces that move on their own (doors, characters,
    // the view model; camera motion excluded). With movingGradients the
    // indirect gradient pass follows such a surface along its motion vector
    // and estimates how much its light changes per frame, relative to its
    // level:
    // - local lights: the unshadowed light of every local light at the
    //   surface point's two poses (position and normal), exact up to shadows;
    // - indirect light: the pose change itself, displacement over
    //   movingLightScale (meters, see sceneScale: the distance over which
    //   indirect light changes completely) plus half the normal's rotation in
    //   radians; and the measured difference to last frame's sample (retraced
    //   with the same random sequence) where it exceeds movingGradientNoise.
    // History is kept as far as that change allows: confidence
    // 1 - change / movingLightTolerance, which leaves 1 / (1 - confidence)
    // frames, so the tolerance is about the relative lag error accepted on a
    // moving surface (lower: less lag, more noise; higher: the reverse).
    // On top of that a blanket rule can lower history with the surface's own
    // speed on screen: confidence falls from 1 at movingHistoryStart to the
    // values below at movingHistoryEnd (pixels per frame). 1 keeps the
    // history, 0 drops it: movingIndirectHistory for the indirect passes on
    // the moving surface, movingNeighborHistory for static surfaces within 16
    // pixels of it at its depth (its contact shadow), movingLocalHistory for
    // the local-light passes.
    bool movingGradients = true;
    float movingLightTolerance = .2f, movingLightScale = 3, movingGradientNoise = .5f;
    float movingHistoryStart = .5f, movingHistoryEnd = 3;
    float movingIndirectHistory = 1, movingNeighborHistory = 0, movingLocalHistory = 1;
    // Native TAA: weight of the current frame where the reprojected history
    // falls between texels (anything moving on screen). Resampling costs
    // detail every frame; a higher rate keeps moving surfaces sharper and
    // leaves fewer frames to anti-alias them (0.05 is the rate at rest).
    float taaMotionRate = .15f;
    // Indirect-light denoiser history in frames, 1-63 (0 = NRD's default,
    // 0.5 s of frames). Longer averages away more of the sparse bounce light
    // and follows lighting changes more slowly.
    uint32_t indirectHistoryFrames = 0;
    // Sky visibility rays at a path's first surface (1-16), each in its own
    // direction from the path's lobe. Indoors only a narrow set of directions
    // reaches an opening: one ray finds it rarely and brightly, which boils
    // after denoising. Each ray is a shadow query; the bounce path is unchanged.
    uint32_t skySamples = 2;
    // Sky rays at a translucent layer's surface (glass, water), at most
    // skySamples: each lit layer casts them on top of the surface behind it.
    uint32_t sheetSkySamples = 2;
    // Local light samples at a translucent layer's own surface (glass, water),
    // at most localSamples: the surface behind it takes localSamples of its
    // own, and a layer's share of them is mostly its dim reflection.
    uint32_t sheetLocalSamples = 1;
    // Sheet path roulette: a front translucent layer's path is traced with
    // the chance that the pixel shows its light (the layer's reflectance and
    // coverage, at least an eighth) and then counts that much more. Water
    // from above reflects a fiftieth of what its path finds. Off: every
    // layer pixel traces its path every frame.
    bool sheetPathRoulette = true;
    // Sky guiding: each world cell (skyGuideCellSize meters over sceneScale)
    // learns which directions its sky rays found the sky in, and the extra
    // sky rays (skySamples above 1) sample those directions with share
    // skyGuideShare, the rest by the BRDF. Diffuse and legacy surfaces only.
    bool skyGuiding = true;
    float skyGuideCellSize = 2, skyGuideShare = .5f;
    uint32_t restirCandidates = 32; // initial light-tree candidates per pixel
    // Neighbor reservoirs per pixel, and where the temporal history is short
    // (a disocclusion: M under a quarter of the cap) the boosted count
    // (RTXDI: 1 and 8). Fewer neighbors correlate the signal less.
    uint32_t restirSpatialSamples = 1, restirDisocclusionSamples = 8;
    float restirSpatialRadius = 30; // pixels
    // Temporal M cap in multiples of the current M. Longer histories correlate
    // the signal over time, which NRD cannot filter (frozen noise); RTXDI
    // uses 20, dxvk-remix 4.
    uint32_t restirTemporalHistory = 20;
    // RTXDI's boiling filter: a reservoir whose weight exceeds the average of
    // its wave's nonzero ones by 10/strength - 9 times is dropped (a rare light
    // flaring through reuse); 0 off. Darkens slightly by design.
    float restirBoilingFilter = .2f;
    // RTXDI permutation sampling: the temporal lookup takes a per-frame
    // shuffled neighbor (2x2 block), decorrelating reused samples.
    bool restirPermutation = true;
    bool restirInitialVisibility = true; // shadow-test the initial winner before reuse
    bool lightVisibilityCulling = true;  // opt-in: ~3 ms on L4D2 c1m1, no gain where the PVS is broad
    // remixapi_InstanceInfoCameraCullingEXT: honour the instances' flags.
    // Camera rays only; lighting is the same either way.
    bool cameraBackFaceCulling = true, cameraVisibilityCulling = true;
    // Meters per world unit. Scales meter-based defaults: denoiser hit
    // distances and guiding cells (Source engine inches: 0.0254).
    float sceneScale = 1;
    uint32_t shadowDebug = 0;
    uint32_t debugView = 0;        // display diagnostics; never selects an integrator
    float sunAngularDiameter = -1; // -1 inherits the distant light's diameter.
    bool rasterPrimary = true;
    // remixapi_MaterialInfoPortalEXT: how many portals one camera ray passes
    // (0..8). Past them, and at a portal's back or without its partner, the
    // portal's surface shows its own material. Camera rays only: the primary
    // surface replacement pass (raster primary with a denoiser) traces them.
    uint32_t rayPortalTeleports = 4;
    // How many ray portals a bounce ray passes (0..8): light through them, so
    // what lies past a portal lights what is in front of it. 0: bounce rays
    // meet a portal as its material, as shadow and light rays always do.
    uint32_t rayPortalLightTeleports = 2;
    // World units in front of the partner's opening where a teleported ray
    // starts: past the partner's own mesh (which may stand off its wall) so
    // its first hit is not the partner portal.
    float rayPortalExitOffset = .25f;
    bool waterIndirectReuse = true;
    // Caustics: light through translucent surfaces with normal maps (water,
    // bumpy glass) focused by their waves or bumps. Strength scales the
    // bending (.4: as the material bends it); contrast raises the result to a
    // power (past 1, brighter lines and darker gaps).
    bool caustics = true;
    float causticsStrength = .4f, causticsContrast = 1;
    // Caustics fade in over this depth (meters, see sceneScale) behind the
    // surface: shallow water and thin glass have none, as light has not yet
    // been focused. 0: at once.
    float causticsDepth = .5f;
    // Thin-film iridescence of materials that have it (remixapi_MaterialIridescenceEXT).
    bool iridescence = true;
    // Subsurface scattering of materials that have it (remixapi_MaterialSubsurfaceEXT).
    bool subsurface = true;
    // RTX Remix's rtx.subsurface.* (which are their setting names): the kinds,
    // their maps, a profile's far side (light through thin parts), a scale of
    // every profile's radius and of every thin surface's thickness.
    DisplacementOptions displacement;
    bool subsurfaceDiffusionProfile = true, subsurfaceThinOpaque = true, subsurfaceTextureMaps = true,
         subsurfaceTransmission = true;
    float subsurfaceProfileScale = 1, subsurfaceThicknessScale = 1;
    bool translucencyDenoiser = true, translucencyReuse = true;
    bool pbrLocalReuse = true; // Experimental previous-frame secondary local lighting.
    bool sky = true;
    bool sharc = true, sharcDebug = false;
    uint32_t sharcCapacityLog2 = 22, sharcDownscale = 5, sharcSceneScale = 15;
    uint32_t sharcAccumulationFrames = 32, sharcStaleFrames = 64;
    // The accumulation window while dynamic geometry moves (shadows cast into
    // the cache follow it); lighting changes use a shorter one of their own.
    uint32_t sharcMotionFrames = 10;
    // An update sample is limited to this multiple of what its cell already
    // holds (0: unlimited), as dxvk-remix's fireflyClampMultiplier.
    float sharcFireflyClamp = 10;
    // The most update paths a frame traces (0: no limit): above it the update
    // grid coarsens past sharcDownscale. The default is 1920x1080 at 5.
    uint32_t sharcMaxUpdatePaths = 82944;
    // Moving surfaces hold cache entries too, at the world position they are at.
    bool sharcDynamicSurfaces = true;
    // PBR surfaces smoother than REMIX_SHARC_PBR_MIN_ROUGHNESS hold cache
    // entries as if they were that rough, where otherwise paths trace on.
    bool sharcGlossySurfaces = true;
    // A path reads the cache only where its spread at the hit covers a cell
    // (footprint > cell diagonal). Off: every cacheable vertex reads it,
    // ~1.5 ms faster on df_range, but coarse far cells read too dark.
    bool sharcFootprintTest = true;
    uint64_t sharcReset = 0; // Runtime action sequence; excluded from profiles.
    bool overrideLight = false;
    float lightDirection[3] = {-0.4f, -0.8f, -0.3f};
    float lightColor[3] = {1, 1, 1};
    float lightIntensity = 3.14159265f;
    // GPU optimizations, each output-identical when on (docs in
    // ui/rendering.cpp). All apply at runtime without a restart.
    // One-sided surfaces become hardware-opaque in their BLAS and one-sided
    // instances reject back faces in traversal instead of in the shader.
    bool hardwareFaceCulling = true;
    // One TLAS over the static and dynamic instances: one traversal per ray.
    bool combinedTlas = true;
    // Boolean shadow and local-light rays stop at their first blocker.
    bool shadowEarlyOut = true;
    // The separate indirect pass as wavefront kernels (path start, each
    // bounce's ray and shading over the paths still going, the result) over
    // per-pixel path records (docs/features/gpu-optimizations.md). Denoised
    // lighting with one sample a pixel; otherwise, and while its kernels
    // compile, the single kernel runs. Off by default: on most scenes the
    // single kernel is now the faster of the two.
    bool wavefrontIndirect = false;
    // Its bounces traced and shaded in kernels of their own; the bounces
    // after them run in one kernel over the paths still going.
    // Two: past the second bounce few paths are left, and the tail kernel (255
    // registers) costs more than the split kernels on the second.
    uint32_t wavefrontBounces = 2;
    // Its split bounces' sun and sky shadow rays in a kernel of their own.
    bool wavefrontShadowQueue = true;
    // With the shadow queue: the split bounces' local light samples in a
    // kernel of their own (pathtrace.comp wavefrontLocalQueue), over vertex
    // records of 112 bytes a pixel; the shade kernels compile without the
    // light sampler. The same image within noise.
    bool wavefrontLocalQueue = true;
    // The painted shade kernel's paint peeled by a kernel of its own
    // (pathtrace.comp wavefrontPeelQueue), over records of 48 bytes a pixel:
    // the painted shade kernel compiles without the peel's queries and the
    // paint's material. The same image within noise.
    bool wavefrontPeelQueue = true;
    // The denoised opaque pass as two launches (pathtrace.comp primaryRole):
    // the first resolves every pixel's primary surface and local light (and
    // shades whole the pixels whose surface needed a traced camera ray or the
    // sheet walk), the second shades the rest from the G-buffer and its
    // results, without the surface fallbacks or the light sampler in its
    // registers. Same image; while either launch compiles, one launch.
    bool splitPrimary = true;
    // Shadow-type rays (sun, sky, local light visibility) settle an opacity
    // micromap's unproved micro-triangles by their baked estimate instead of
    // the shader's alpha test (VK_EXT_opacity_micromap's forced two states).
    // 1: the indirect pass's, the radiance cache's and every sky ray; 2: the
    // primary surface's sun and local light shadows too. Foliage shadow edges
    // follow the micro-triangles (docs/features/gpu-optimizations.md).
    uint32_t shadowMicromap2State = 2;
    // Diagnostics, wrong images: 1 traces every ray with all geometry opaque
    // (what traversal alone costs), 2 accepts every non-opaque candidate
    // without its alpha test (the candidate round trips without texture work).
    uint32_t traversalDebug = 0;
    // Alpha-tested geometry carries VK_EXT_opacity_micromap data, so
    // traversal settles proved micro-triangles without the shader's alpha
    // test (docs/features/gpu-optimizations.md). No effect without device
    // support. opacityMicromapLevel: the deepest subdivision (1-8); micromaps
    // bake in the background and attach a few frames after their surfaces.
    bool opacityMicromaps = false;
    uint32_t opacityMicromapLevel = 8;
    // DLSS 5 Neural Uplift (DLSS-NR)
    bool neuralUplift = false;
    uint32_t neuralUpliftPasses = 1;
    uint32_t neuralUpliftPreset = 0;
    uint32_t neuralUpliftStyle = 0;
    float neuralUpliftIntensity = 1.0f;
    float neuralUpliftStyleStrength = 1.0f;
    float neuralUpliftLocalStructureStrength = 1.0f;
    float neuralUpliftSkinStructureStrength = -1.0f;
    bool neuralUpliftAutoMask = true;
    bool neuralUpliftDepthInverted = false;
    float neuralUpliftMotionVectorScale = 1.0f;
    uint32_t neuralUpliftFeatureId = 18;
    bool neuralUpliftBypassCallerCheck = true;
    bool operator==(const TraceOptions &) const = default;
  };
  // Options as the tracer applies them: ReSTIR DI runs in the combined
  // separate local-lighting pass.
  inline TraceOptions normalized(TraceOptions options) {
    if (options.restir)
      options.separateLocalLighting = 3;
    return options;
  }
} // namespace remix
