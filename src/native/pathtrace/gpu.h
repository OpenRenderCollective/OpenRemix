#pragma once
#include "platform/failure.h"
#include "scene/water.h"
#include "platform/memory_release.h"
#include <future>
#include "pathtrace/buffer_cache.h"
#include "pathtrace/frame_tables.h"
#include "pathtrace/lean_policy.h"
#include "pathtrace/renderer.h"
#include "pathtrace/shader_code.h"
#include "pathtrace/software_bvh.h"
#include <unordered_map>
#include "pathtrace/tlas_policy.h"
#include "pathtrace/volume_policy.h"
#include "scene/physics.h"
#include "scene/portals.h"
#include "platform/gpu_timers.h"
#include "platform/timing.h"
#include "platform/workers.h"
#include "scene/emission.h"
#include "scene/light_bvh.h"
#include "scene/light_gather.h"
#include "scene/opacity.h"
#include "scene/relief_shell.h"
#include "scene/static_scene.h"
#include "scene/up_axis.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_set>

namespace remix::trace::detail {
  // Per-dispatch switches of the tracing stages (pathtrace.comp `features`),
  // pushed with each pipeline by Gpu::bindTrace.
  enum Feature : uint32_t {
    featureDecals = 1,
    featureRoulette = 2,
    featurePbrReuse = 4,
    featureAngularEmitters = 8,
    featureFirstOpaqueHit = 16,
    featureMultiSheetFallback = 32, // the composition pass composes layered pixels itself
    // Light sampling (the stage's guidingCapable specialization gates the last three).
    featureLocalLights = 64,
    featureLocalGuiding = 128,
    featureSmallSet = 256,
    featureResampling = 512,
    // The opaque pipeline over the split primary producer's list (pathtrace.comp primaryListLaunch).
    featurePrimaryList = 1024,
    // The composition stages take the media from the camera fog pass (pathtrace.comp cameraFogPass).
    featureCameraFogPass = 2048,
    // Its scattered light at half resolution (TraceOptions::volumetricHalfResolution, pathtrace.comp cameraFogHalf).
    featureCameraFogHalf = 4096,
    // The wavefront kernels' turn for the front sheets' paths, and the sheet lighting pass after it (pathtrace.comp
    // sheetRound).
    featureSheetRound = 16384,
    // The single-sheet composition over the layered tiles, their layered pixels alone (pathtrace.comp
    // layeredComposition).
    featureLayeredComposition = 8192,
    // The composition stages multiply the opaque surfaces by the host's paint (PathTracer::SurfacePaint,
    // pathtrace.comp surfacePaint).
    featureSurfacePaint = 32768,
  };
  // What a stage outside the lighting selection sees: decals, local lights
  // and guiding on (as their constants' defaults were), the rest off.
  inline constexpr uint32_t defaultFeatures = featureDecals | featureLocalLights | featureLocalGuiding;
  inline constexpr uint32_t featuresOffset = 28; // after the composite's fragment constants
  inline constexpr VkPushConstantRange pushRanges[] = {{VK_SHADER_STAGE_FRAGMENT_BIT, 0, featuresOffset},
                                                       {VK_SHADER_STAGE_COMPUTE_BIT, featuresOffset, 4}};
  using namespace scene;

  inline void check(VkResult result, std::source_location where = std::source_location::current()) {
    if (result != VK_SUCCESS)
      platform::raise(result, where);
  }
  inline VkDeviceSize align(VkDeviceSize value, VkDeviceSize alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
  }
  struct Image {
    VkDevice device = VK_NULL_HANDLE;
    VkImage handle = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    ~Image() {
      if (view)
        vkDestroyImageView(device, view, nullptr);
      if (handle)
        vkDestroyImage(device, handle, nullptr);
      MemoryRelease::free(device, memory);
    }
  };
  struct Arena {
    std::unique_ptr<Buffer> buffer;
    std::map<VkDeviceSize, VkDeviceSize> free;
    void release(VkDeviceSize offset, VkDeviceSize size) {
      auto next = free.lower_bound(offset);
      if (next != free.begin()) {
        auto before = std::prev(next);
        if (before->first + before->second == offset) {
          offset = before->first;
          size += before->second;
          free.erase(before);
        }
      }
      if (next != free.end() && offset + size == next->first) {
        size += next->second;
        free.erase(next);
      }
      free.emplace(offset, size);
    }
  };
  // A VK_EXT_opacity_micromap object, its storage and its build input (the
  // micro-triangle data and triangle array). Every BLAS built with it holds it.
  struct Micromap {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyMicromapEXT destroy = nullptr;
    std::unique_ptr<Buffer> storage, input;
    VkMicromapEXT handle = VK_NULL_HANDLE;
    VkDeviceAddress data = 0, triangles = 0; // In input, 256-byte aligned.
    std::vector<VkMicromapUsageEXT> usage;   // Of the whole triangle array.
    VkMicromapBuildSizesInfoEXT sizes = {.sType = VK_STRUCTURE_TYPE_MICROMAP_BUILD_SIZES_INFO_EXT};
    bool pending = true; // Not built yet (PathTracer::Gpu::buildBottom).
    ~Micromap() {
      if (handle)
        destroy(device, handle, nullptr);
    }
  };
  // Bounds of the software bottom levels by address, for the top level build.
  struct SoftwareBounds {
    float low[3], high[3];
  };
  using SoftwareBoundsTable = std::unordered_map<VkDeviceAddress, SoftwareBounds>;
  struct Accel {
    VkDevice device;
    PFN_vkDestroyAccelerationStructureKHR destroy;
    // Without ray queries (PathTracer::Gpu::software): no handle; the words
    // of a software structure (pathtrace/software_bvh.h), which address is
    // of, and the table its bounds are listed in (bottom levels).
    std::shared_ptr<Buffer> software;
    std::shared_ptr<SoftwareBoundsTable> softwareBounds;
    std::shared_ptr<Arena> arena;
    std::shared_ptr<const Micromap> micromap; // Referenced by this BLAS's geometries.
    VkDeviceSize offset = 0, size = 0;
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    ~Accel() {
      if (handle)
        destroy(device, handle, nullptr);
      if (softwareBounds)
        softwareBounds->erase(address);
      if (arena)
        arena->release(offset, size);
    }
  };
  struct TraceVertex {
    float position[4] = {};
    float uv[4] = {};
    float color[4] = {};
  };
  // TraceSurface: pathtrace/frame_tables.h.
  static_assert(sizeof(TraceVertex) == 48);
  struct alignas(16) Frame {
    Matrix inverseCamera, camera;
    float eye[4] = {}, direction[4] = {}, radiance[4] = {}; // radiance w: the sun's volumetric scale
    uint32_t config[4] = {}, target[4] = {};
    float jitter[4] = {};      // primary offset; z water reuse, w blue-noise sun/local bits
    float skyRadiance[4] = {}; // linear uniform environment; w: its texture + 1, -1 a uniform dome
    uint64_t sharcHash = 0, sharcAccumulation = 0, sharcResolved = 0, sharcCounters = 0;
    uint32_t sharcConfig[4] = {};
    float sharcGrid[4] = {}, sharcPreviousCamera[4] = {};
    float sun[4] = {}; // tangent of angular radius, SIGMA active, debug view, raw local-distance diagnostic
    uint64_t lightNodes = 0, lightEmitters = 0;
    uint32_t localConfig[4] = {};
    float localScale[4] = {};
    uint64_t lightGuideRead = 0, lightGuideWrite = 0;
    uint32_t lightGuideConfig[4] = {}; // capacity, node count, inverse cell size (float bits), leaf remap entries
    uint64_t torchNodes = 0, torchEmitters = 0, emissiveNodes = 0, emissiveEmitters = 0;
    uint32_t splitLocal[4] = {}; // mode, torch count, emissive count, debug view
    uint64_t reuseRead = 0, reuseWrite = 0;
    uint32_t reuseConfig[4] = {}; // previous frame valid, diagnostics, ray counter address low/high
    uint64_t indirectResults = 0, blueNoise = 0;
    float firefly[4] = {};       // outgoing local direct / indirect luminance limits; meter guide; middle-grey radiance
    uint32_t pathConfig[4] = {}; // adaptive termination, minimum completed bounces, sheet flags (1 traced indirect, 2
                                 // local lights), secondary ray mask
    float domeTransform[3][4] = {};
    uint64_t visibilityNodes = 0, visibilityLeaves = 0, visibilityTable = 0;
    uint64_t movedLights = 0;          // scene::MovedLight pairs, count in visibilityConfig[1]
    uint32_t visibilityConfig[4] = {}; // table row words, moved light count, light-tree nodes in the table, terminator
                                       // lift max doubled area (units², float bits)
    float visibilityProbe[4] = {}; // world units: probe offset above the surface, decal attachment distance; texture
                                   // footprint scale (render/output size); ray offset (ULPs)
    uint64_t restirCurrent = 0, restirHistoryRead = 0, restirHistoryWrite = 0, restirRemap = 0;
    uint32_t restirConfig[4] = {}; // candidates, spatial samples, temporal M cap, flags (1 initial visibility)
    float restirParams[4] =
        {}; // spatial radius (pixels), emitter count, boiling filter strength, contact gap (world units)
    uint64_t regirRead = 0, regirWrite = 0, regirSlots = 0;
    // Caustics (visibility.glsl causticTint): strength (8 bits) and contrast
    // (8 bits, in 32nds), then the half float focus depth in world units
    // (bits 16-31); 0 off.
    uint64_t caustics = 0;
    uint32_t regirConfig[4] = {}; // cell capacity, slots per cell, cells per world unit (float bits), active
    // lightCookies: each light cookie slot's texture in this frame's table + 1.
    uint64_t orcaTable = 0, lightCookies = 0;
    uint32_t orcaConfig[4] = {}; // entry capacity, sparse tile size, voxel levels, active
    float orcaParams[4] = {};    // smallest voxel (world units), level growth, minimum samples, maximum relative error
    // remixapi_InstanceInfoMaskEXT CUT. cutConfig: first coverage texture + 1
    // (0: nothing cuts), coverage textures. cutSlots: four bits per mask
    // group (1..32), its coverage texture (from the first) + 1 or 0.
    uint32_t cutConfig[4] = {}, cutSlots[4] = {};
    // remixapi_InstanceInfoCameraCullingEXT. cameraNodes: the visibility
    // partition's nodes; cameraLeaves: a bit per leaf, set where the camera
    // sees the leaf (both zero unless visibility culling is active).
    // cameraCull: active flags (1 back faces, 2 visibility), the distance
    // before a surface at which a camera ray is located (float bits).
    uint64_t cameraNodes = 0, cameraLeaves = 0;
    uint32_t cameraCull[4] = {};
    // Sparse rendering (sparse.cpp): the selected pixels, their count and
    // indirect dispatch. sparseConfig: active, threshold levels passed of 256, the sheet resolve active.
    uint64_t sparseList = 0, sparseCount = 0;
    uint32_t sparseConfig[4] = {};
    // Volumetrics (volume.cpp, volume.glsl). volumeConfig: active, cells per
    // side, levels, update interval. volumeFrame: update counter, history
    // samples, march steps, reset. volumeParams: smallest cell (world units),
    // march distance, scattered light scale, base height. volumeMedium:
    // scattering albedo, extinction per world unit. volumeHeight: up axis,
    // density falloff per world unit. volumeEye/Previous: the windows' centre.
    // Raster fog (x 0, y 1) has its own in volumeMedium and volumeParams
    // (volume_policy.h rasterFog).
    uint64_t volumeGrid = 0;
    // Seconds of the runtime's clock (wrapped), zero without scrolling maps or
    // during progressive reference accumulation; the world's
    // up axis (0 x, 1 y, 2 z: rtx.native.pathtrace.volumetricUpAxis).
    float animationTime = 0, upAxis = 2;
    uint32_t volumeConfig[4] = {}, volumeFrame[4] = {};
    float volumeParams[4] = {}, volumeMedium[4] = {}, volumeHeight[4] = {};
    float volumeEye[4] = {}, volumePrevious[4] = {};
    // remixapi_CameraMediumEXT: transmittance colour, measurement distance (0: in air).
    float cameraMedium[4] = {};
    uint64_t sheetResults = 0; // SheetResults: the sheet lighting pass's transport
    // Sky guiding (sky_guiding.cpp, sky_guiding.glsl): each world cell's
    // learned sky directions, last frame's (read, 0: none yet) and this
    // frame's. skyGuideConfig: slot capacity, cells per world unit (float
    // bits), guided share of the extra sky rays (float bits), active.
    uint64_t skyGuideRead = 0;
    uint64_t skyGuideWrite = 0;
    // IES profiles (scene/ies.h): kIesBins floats each, a sphere emitter's
    // corners[2].x the profile + 1.
    uint64_t iesProfiles = 0;

    uint32_t skyGuideConfig[4] = {};
    // Camera rays (pathtrace.comp ray()): inverseCamera relative to the eye,
    // which the shader adds back. In single precision the absolute matrix
    // holds the eye's translation scaled by the inverse near plane, and loses
    // the ray directions to rounding far from the origin (near geometry such
    // as a view model jitters as the camera moves).
    Matrix inverseCameraRelative{};
    // Local occlusion probes (pathtrace.comp, localOcclusionConfidence): per
    // pixel, the arrived share of its local light, last frame's (0: none)
    // and this frame's. localProbeParams: movingShadowBlur, shadowTerminatorSoften, emissiveSpecularRoughness,
    // terminator lift length.
    uint64_t localProbeRead = 0, localProbeWrite = 0;
    float localProbeParams[4] = {};
    // Volumetric source shares: sun, lights, emissive surfaces, sky.
    float volumeLightScales[4] = {1, 1, 1, 1};
    // The NUMOS sky's cloud shadow (sky::Renderer::cloudShadow): rows taking
    // a world position (w 1) to (u, v, slice) in its box; cloudShadowConfig:
    // its texture + 1 (0: none), slices.
    float cloudShadow[3][4] = {};
    uint32_t cloudShadowConfig[4] = {};
    // A bit per texture slot (slot / 32, its bit slot % 32): the slot holds
    // sRGB-encoded texels (stored UNORM), decoded with pow 2.2 (scene.glsl).
    uint32_t srgbTextures[32][4] = {};
    // Path inspector (pathtrace.comp pathDebugRecord): its record buffer's
    // address (low, high words), the pixel (x | y << 16; ~0 none) and the
    // record capacity.
    uint32_t pathDebug[4] = {0, 0, ~0u, 0};
    // remixapi_CameraScreensEXT by slot (scene::ScreenCameras): position and
    // flags (w: 1 set, plus 2 when it moved since the last frame: the screen's
    // history restarts), right and up scaled to the image plane's half
    // extents, forward.
    float screenCameras[8][4][4] = {};
    uint64_t sheetMaterials = 0; // Descriptor-indexed measured-sheet optics.
    // remixapi_InstanceInfoWoundCutEXT: the frame's wound vertices
    // (vertex-wound.comp; 0: none); scene units per metre of a subsurface
    // radius (rtx.subsurface.diffusionProfileScale in them) and the thickness scale.
    uint64_t woundVertices = 0;
    float subsurfaceUnits = 0, subsurfaceThickness = 1;
    uint64_t waterField = 0; // waves on the water (water_waves.glsl); 0: none
    // remixapi_MaterialInfoPortalEXT by index (scene::RayPortals): the rows of
    // the map to the partner portal, then the front's normal with flags (w: 1
    // the pair is open, plus 2 when it moved since the last frame: what is
    // seen through it restarts its history). rayPortalConfig: teleports per
    // camera ray (rtx.native.pathtrace.rayPortalTeleports), the exit offset
    // (float bits, rtx.native.pathtrace.rayPortalExitOffset), teleports per
    // bounce ray (rtx.native.pathtrace.rayPortalLightTeleports), 1 when some
    // pair is open (the sun's shadow rays then look for portals).
    // rayPortalPlanes: each opening's plane (scene::RayPortals::planes).
    alignas(16) float rayPortals[scene::rayPortalSlots][4][4] = {};
    uint32_t rayPortalConfig[4] = {};
    float rayPortalPlanes[scene::rayPortalSlots] = {};
    // rtx.native.pathtrace.wavefrontIndirect: the wavefront indirect kernels'
    // path records (pathtrace.comp WavefrontPlanes; 0: off), the distance
    // between their planes in 16-byte elements and flags (bit 0: the shadow
    // queue, rtx.native.pathtrace.wavefrontShadowQueue).
    uint64_t wavefrontPaths = 0;
    uint32_t wavefrontStride = 0, wavefrontFlags = 0;
    // rtx.native.pathtrace.splitPrimary: the split primary's per-pixel
    // results (pathtrace.comp PrimaryLocals; 0: the opaque pass in one launch).
    uint64_t primaryLocal = 0;
    // The sheet passes' tiles (sheet_tiles.cpp, pathtrace.comp SheetTiles; 0:
    // they launch over the screen).
    uint64_t sheetTiles = 0;
    // rayPortals as the previous traced frame had them (zero for a pair that
    // was closed then; this frame's after a history reset): what is seen
    // through a pair that moved is reprojected through its previous map.
    alignas(16) float previousRayPortals[scene::rayPortalSlots][4][4] = {};
    // remixapi_DrawVolumeShaftsEXT: the shafts drawn (volumeShaftConfig[0]),
    // 5 vec4 each (volume_policy.h packVolumeShaft).
    alignas(16) float volumeShafts[volumeShaftSlots][5][4] = {};
    uint32_t volumeShaftConfig[4] = {};
    // Raster fog's density noise (volume.cpp, pathtrace.comp rasterFogDensity):
    // strength (0: none), cells per world unit, reach (world units), the fog
    // colour's samples; the wind's offset in the noise's cells (wrapped), the
    // warp's phase; the sun glow's noise: the wind's offset in its cells, its
    // cells per world unit (0: the fog's noise); octaves, warp (cells),
    // radians a pixel spans.
    float volumeNoise[4] = {}, volumeNoiseOffset[4] = {}, volumeNoiseSun[4] = {}, volumeNoiseDetail[4] = {};
    // SCCR displacement (relief.glsl; rendering.cpp fills them, zero: off).
    // reliefConfig: x flags (relief.glsl reliefFlag*), y cone steps | binary
    // steps << 8 | shadow cone steps << 16 | indirect shadow steps << 24,
    // z most iterations | shell steps << 16, w shell prisms | shell shadow
    // prisms << 8. reliefDepth: in and out factors, reference world units
    // per UV, largest world-unit depth scale (1: off). reliefParams: step LOD
    // scale (0 off), curvature scale (0 off), zero plane (negative: the
    // material's split), indirect shadow footprint scale. reliefShell: the
    // shell march's hand-off distance (0: no shell march); reliefShell[2..3]
    // hold the uint64 device address of PsrShadeQueue (0: none).
    uint32_t reliefConfig[4] = {};
    float reliefDepth[4] = {}, reliefParams[4] = {}, reliefShell[4] = {};
    // Compacted fallback pixel list written by sharcIndirectFastTemporal and
    // indirect-dispatched by sharcIndirectTemporal (0: single-launch).
    uint64_t indirectFallback = 0;
    uint32_t indirectFallbackPad[2] = {};
    // Physics effects (scene::FlowRender, flow_volume.glsl): Flow's fire and
    // smoke. flowCells: every box's brick map and bricks (scene::FlowVolumeBox).
    // flowConfig: boxes (0: none), most march steps, the emission table's
    // top temperature and metres per world unit (float bits). flowMedia: each
    // box's extinction per metre at density 1, its smoke's albedo (unorm4x8
    // bits), and what its hottest gas takes of the light through it, per metre
    // (flowMedium: the first box's). Extinction below 0: its magnitude, and the
    // box's temperatures are how dark its smoke is (0 to 1), not heat. flowBoxes:
    // per box its minimum (w: bricks along x, bits), maximum (w: along y),
    // (bricks along z, the map's first word, 0, 0) as bits, its fire's power
    // (rgb, per steradian; w: a unorm2x16 of the contrast / 8 and the mean smoke / 16) and
    // its fire's centre (w: spread).
    // flowEmission: the temperature to radiance table (rgb, w temperature).
    // flowLight: the volumetrics' cells (volume.glsl; 0: none lit this frame),
    // the scene's light at the smoke. The first box's two spare words describe
    // them: the finest cell's size in world units, and cells a side with the
    // levels in the upper half.
    uint64_t flowCells = 0, flowLight = 0;
    uint32_t flowConfig[4] = {};
    float flowMedium[4] = {};
    alignas(16) float flowBoxes[scene::flowVolumeSlots][5][4] = {};
    float flowEmission[scene::flowEmissionEntries][4] = {};
    float flowMedia[scene::flowVolumeSlots][4] = {};
  };
  static_assert(offsetof(Frame, previousRayPortals) == 2944 && offsetof(Frame, volumeShafts) == 3456 &&
                offsetof(Frame, volumeNoise) == 3456 + volumeShaftSlots * 80 + 16 &&
                offsetof(Frame, reliefConfig) == 3456 + volumeShaftSlots * 80 + 80 &&
                offsetof(Frame, indirectFallback) == 3456 + volumeShaftSlots * 80 + 144 &&
                offsetof(Frame, flowCells) == 3456 + volumeShaftSlots * 80 + 160 &&
                sizeof(Frame) == 3456 + volumeShaftSlots * 80 + 160 + 16 + 32 + scene::flowVolumeSlots * 80 +
                                     scene::flowEmissionEntries * 16 + scene::flowVolumeSlots * 16);
  static_assert(offsetof(Frame, sheetMaterials) == 2320 && offsetof(Frame, woundVertices) == 2328 &&
                offsetof(Frame, subsurfaceUnits) == 2336 && offsetof(Frame, waterField) == 2344 &&
                offsetof(Frame, rayPortals) == 2352 && offsetof(Frame, rayPortalPlanes) == 2880 &&
                offsetof(Frame, wavefrontPaths) == 2912 && offsetof(Frame, primaryLocal) == 2928 &&
                offsetof(Frame, screenCameras) == 1808 && offsetof(Frame, srgbTextures) == 1280 &&
                offsetof(Frame, pathDebug) == 1792 && offsetof(Frame, localProbeRead) == 1168 &&
                offsetof(Frame, localProbeParams) == 1184 && offsetof(Frame, volumeLightScales) == 1200 &&
                offsetof(Frame, cloudShadow) == 1216 && offsetof(Frame, cloudShadowConfig) == 1264 &&
                offsetof(Frame, inverseCameraRelative) == 1104 && offsetof(Frame, skyGuideRead) == 1064 &&
                offsetof(Frame, skyGuideConfig) == 1088 && offsetof(Frame, volumeGrid) == 912 &&
                offsetof(Frame, volumePrevious) == 1024 && offsetof(Frame, sparseList) == 880 &&
                offsetof(Frame, sparseConfig) == 896 && offsetof(Frame, cameraCull) == 864 &&
                offsetof(Frame, cutConfig) == 816 && offsetof(Frame, orcaParams) == 800 &&
                offsetof(Frame, regirConfig) == 752 && offsetof(Frame, restirCurrent) == 656 &&
                offsetof(Frame, visibilityNodes) == 592 && offsetof(Frame, pathConfig) == 528 &&

                offsetof(Frame, firefly) == 512 && offsetof(Frame, indirectResults) == 496 &&
                offsetof(Frame, lightGuideRead) == 384 && offsetof(Frame, lightGuideConfig) == 400 &&
                offsetof(Frame, lightNodes) == 336 && offsetof(Frame, localConfig) == 352 &&
                offsetof(Frame, localScale) == 368 && offsetof(Frame, skyRadiance) == 224 &&
                offsetof(Frame, sharcHash) == 240 && offsetof(Frame, sharcConfig) == 272 &&
                offsetof(Frame, sharcGrid) == 288 && offsetof(Frame, sharcPreviousCamera) == 304 &&
                offsetof(Frame, sun) == 320);
  inline void barrier(VkCommandBuffer command, VkPipelineStageFlags source, VkAccessFlags writes,
                      VkPipelineStageFlags destination, VkAccessFlags reads) {
    VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = writes, .dstAccessMask = reads};
    vkCmdPipelineBarrier(command, source, destination, 0, 1, &b, 0, nullptr, 0, nullptr);
  }
  constexpr VkBufferUsageFlags inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  constexpr VkPipelineStageFlags buildStage = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
  constexpr VkAccessFlags asRead = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
  constexpr VkAccessFlags asWrite = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
} // namespace remix::trace::detail

namespace remix::sky {
  class Renderer;
}
namespace remix {
  struct PathTracer::Gpu {
    remixapi_FramePerformanceEXT performance{.structSize = sizeof(remixapi_FramePerformanceEXT)};
    remixapi_FrameBreakdownEXT breakdown{.structSize = sizeof(remixapi_FrameBreakdownEXT)};
    uint64_t materialTicks = 0, temporalTicks = 0;
    // REMIX_FRAME_DIGEST: address-free hash of the prepared GPU inputs.
    const bool digestEnabled = std::getenv("REMIX_FRAME_DIGEST") != nullptr;
    uint64_t digest = 0;
    std::vector<std::shared_ptr<trace::detail::BufferMemory>> bufferMemory;
    // The next block of each memory type in use, allocated ahead on another
    // thread: allocating device memory takes the driver tens of milliseconds
    // here, which a frame that needed a new block (a new mesh's acceleration
    // structure, a grown table) used to wait for.
    static constexpr VkDeviceSize bufferBlockSize = 32 * 1024 * 1024;
    std::vector<std::pair<uint32_t, std::future<std::shared_ptr<trace::detail::BufferMemory>>>> spareBufferMemory;
    // A spare is not allocated the moment its predecessor is taken: the driver
    // serializes its memory calls, and the frames that fill a block are the
    // ones creating buffers, which then waited behind the allocation (20 ms
    // and more, on the render thread). It is asked for here and allocated in
    // the first frame that follows one without a new buffer (launchSpares).
    struct SpareWanted {
      uint32_t type = 0;
      bool host = false;
      uint32_t frames = 0;
    };
    std::vector<SpareWanted> sparesWanted;
    uint64_t buffersCreated = 0, buffersSeen = 0;
    void launchSpares();
    // `warm`: also pays the driver's first-use costs (for a spare, off the render thread).
    static std::shared_ptr<trace::detail::BufferMemory> allocateBufferMemory(VkDevice device, VkDeviceSize size,
                                                                             uint32_t type, bool host, bool warm,
                                                                             bool local = true);
    using Buffer = trace::detail::Buffer;
    using Image = trace::detail::Image;
    using Arena = trace::detail::Arena;
    using Accel = trace::detail::Accel;
    using Micromap = trace::detail::Micromap;
    using TraceVertex = trace::detail::TraceVertex;
    using TraceSurface = trace::detail::TraceSurface;
    using Frame = trace::detail::Frame;

    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    // The device has no ray queries: acceleration structures are built on the
    // CPU (pathtrace/software_bvh.h) and the shaders traverse them
    // (trace::setSoftwareRayQuery). None of the acceleration structure
    // entry points below are loaded.
    bool software = false;
    std::shared_ptr<trace::detail::SoftwareBoundsTable> softwareBounds =
        std::make_shared<trace::detail::SoftwareBoundsTable>();
    // A software structure's words in device memory, as an Accel.
    std::shared_ptr<Accel> softwareAcceleration(VkCommandBuffer command, trace::software::Structure &structure,
                                                bool bottom);
    // refit: the instances of the last build, moved (the TLAS policy's update).
    struct Tlas;
    void buildSoftwareTop(VkCommandBuffer command, Tlas &top,
                          const std::vector<VkAccelerationStructureInstanceKHR> &instances, bool refit);
    VkPhysicalDeviceMemoryProperties memory = {};
    VkPhysicalDeviceProperties properties = {};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProperties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    PFN_vkCreateAccelerationStructureKHR createAs = nullptr;
    PFN_vkDestroyAccelerationStructureKHR destroyAs = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR getAsAddress = nullptr;
    PFN_vkGetBufferDeviceAddress getBufferAddress = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR buildSizes = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR buildAs = nullptr;
    PFN_vkCmdCopyAccelerationStructureKHR copyAs = nullptr;
    PFN_vkCmdWriteAccelerationStructuresPropertiesKHR writeAsProperties = nullptr;
    // VK_EXT_opacity_micromap (null without device support).
    PFN_vkCreateMicromapEXT createMicromap = nullptr;
    PFN_vkDestroyMicromapEXT destroyMicromap = nullptr;
    PFN_vkGetMicromapBuildSizesEXT micromapBuildSizes = nullptr;
    PFN_vkCmdBuildMicromapsEXT cmdBuildMicromaps = nullptr;
    PFN_vkCmdPipelineBarrier2KHR pipelineBarrier2 = nullptr;
    // The deepest 4-state subdivision the device builds (0: no micromaps).
    uint32_t micromapLevelLimit = 0;
    std::unique_ptr<Buffer> micromapScratch;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline transparencyCompute{}, temporalTransparencyCompute{};
    VkPipeline singleTransparencyCompute{}, singleTemporalTransparencyCompute{}, frontGuidesCompute{}, psrCompute{},
        psrShadeCompute{};
    // The front sheet's lighting (SHEET_LIGHTING_PASS) for the single-sheet
    // composition pass, and its transport (16 bytes a pixel), then the camera
    // fog pass's (CAMERA_FOG_PASS: the media and depth for every composition
    // stage, 16 bytes a pixel).
    VkPipeline sheetCompute{}, sheetTemporalCompute{}, cameraFogCompute{};
    bool multiSheetFailed = false; // the multi-sheet pass's compile failed: the composition pass composes layers
    std::unique_ptr<Buffer> sheetResults;
    // Compacted reflection-shading work queue written by PSR_PASS and
    // indirect-dispatched by PSR_SHADE_PASS (16-byte header + 64 bytes/pixel).
    std::unique_ptr<Buffer> psrShadeQueue;
    // rtx.native.pathtrace.splitPrimary: the producer's results for the
    // consumer, 48 bytes a pixel, then the listed launch's arguments and
    // pixels (pathtrace.comp PrimaryLocals).
    std::unique_ptr<Buffer> primaryLocal;
    VkPipeline compute = VK_NULL_HANDLE, composite[2] = {};
    VkPipeline splitDirectCompute = VK_NULL_HANDLE;
    struct IndirectPass {
      std::unique_ptr<Buffer> results;
      VkPipeline pipeline = VK_NULL_HANDLE;
      bool active = false, failed = false;
      bool missingSaid = false; // the log says that the pass is still compiling
      // 2: the indirect bounces trace in their own pass (the default: the
      // opaque pass and it each carry one copy of the light sampler, and
      // compile in half the time of the combined kernel). 1: only for combined
      // lighting without SHARC queries (REMIX_SPLIT_INDIRECT=auto). 0: off (=0).
      uint32_t mode = [] {
        const auto *value = std::getenv("REMIX_SPLIT_INDIRECT");
        return !value ? 2u : std::strcmp(value, "0") == 0 ? 0u : std::strcmp(value, "auto") == 0 ? 1u : 2u;
      }();
      const char *modeFile = std::getenv("REMIX_INDIRECT_MODE_FILE");
      uint64_t controlReset = UINT64_MAX;
      // rtx.native.pathtrace.wavefrontIndirect: the pass as small kernels
      // (pathtrace.comp WAVEFRONT_PASS: start; per bounce arguments, trace
      // and shade over the bounce's live paths; finish) over the path records
      // in `paths`: wavefrontPlanes 16-byte planes a pixel, then the queue
      // header, three lists of 4 bytes a pixel and a region the start kernel's
      // sky rays (16 bytes each) and, with the shadow queue, the shade
      // kernels' shadow rays (48 bytes a pixel) take in turn (pathtrace.comp
      // WavefrontQueue).
      // Dispatched only while every kernel exists, else the single kernel
      // runs. Temporal (denoised) lighting, one sample a pixel.
      static constexpr uint32_t wavefrontPlanes = 13, wavefrontQueueHeader = 1024, wavefrontMaxBounces = 16;
      // start, trace, shade, finish, tail, shadow, shade leaving its shadow
      // rays, sky, the two shade kernels without the paint peel, arguments
      // ...; then the local light queue's kernel (wavefrontLocalQueue), whose
      // vertex records (wavefrontLocalPlanes of 16 bytes a pixel) follow the
      // shadow rays' region.
      // Last, the paint peel queue's kernel (wavefrontPeelQueue), whose
      // records (wavefrontPeelPlanes of 16 bytes a pixel) follow those. (The
      // shadow rays' region is at least three planes: the records' places.)
      // The four shade kernels (2, 6, 8, 9) are not here but in `shades`.
      static constexpr size_t wavefrontKernels = 13;
      static constexpr uint32_t wavefrontLocalPlanes = 8, wavefrontPeelPlanes = 3;
      static VkDeviceSize wavefrontBytes(VkDeviceSize pixels, bool shadows, uint32_t skyRays, bool locals, bool peels) {
        return pixels * wavefrontPlanes * 16 + wavefrontQueueHeader + (pixels * 3 * 4 + 15) / 16 * 16 +
               pixels * std::max<VkDeviceSize>(shadows || peels ? 48 : 0, 16 * skyRays) +
               (shadows && locals ? pixels * wavefrontLocalPlanes * 16 : 0) +
               (peels ? pixels * wavefrontPeelPlanes * 16 : 0) +
               // The deferred local samples' light guide observations (one plane).
               (shadows ? pixels * 16 : 0);
      }
      VkPipeline wavefront[wavefrontKernels] = {};
      // The shade kernels of one choice of queues (shadow 1, local lights 2,
      // paint peel 4: Frame::wavefrontFlags), compiled for it from the start:
      // the paths with paint in front of their receiver, and the rest. A
      // change of the queues compiles the new choice's beside the old, which
      // runs (`queues`) until they are ready.
      struct Shades {
        VkPipeline painted = VK_NULL_HANDLE, plain = VK_NULL_HANDLE;
      } shades[8];
      uint32_t queues = 0;
      static uint32_t queueChoice(const TraceOptions &o) {
        return (o.wavefrontShadowQueue ? 1u : 0u) | (o.wavefrontShadowQueue && o.wavefrontLocalQueue ? 2u : 0u) |
               (o.wavefrontPeelQueue ? 4u : 0u);
      }
      std::unique_ptr<Buffer> paths;
      bool wavefrontActive = false, wavefrontFailed = false;
      // Lean bounce-1 SHARC fast-path kernel + compacted fallback pixel list
      // (16-byte VkDispatchIndirectCommand+count header + 4 bytes/pixel).
      VkPipeline fastPipeline = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> fallback;
      bool fastActive = false, fastFailed = false;
    } indirectPass;
    void configureIndirect(Frame &frame, const TraceOptions &options, bool querySharc);
    void configureWavefront(Frame &frame, const TraceOptions &options, bool wanted);
    void configureIndirectFast(Frame &frame, const TraceOptions &options, bool querySharc);
    // Whether the separate indirect pass is built for these options.
    bool indirectPlanned(const TraceOptions &options) const {
      return indirectPass.mode != 0 && !indirectPass.failed && options.bounces != 0 && !options.sparseRendering;
    }
    // Whether that pass runs as wavefront kernels: the single kernel, one of
    // the largest stages, is then not compiled at all.
    bool wavefrontPlanned(const TraceOptions &options) const {
      return indirectPlanned(options) && options.wavefrontIndirect && options.samples == 1 &&
             !indirectPass.wavefrontFailed;
    }
    void configureProfile(const TraceOptions &options);
    void destroyIndirect();
    // A lighting pipeline's variants (selectLightingPipeline), keyed by the
    // variant bits; the pair's bool: a request was made (its result pending
    // while the pipeline is null).
    struct LightingPipeline {
      const uint32_t *code = nullptr;
      size_t bytes = 0;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      std::map<uint32_t, std::pair<VkPipeline, bool>> specialized;
      // A variant still compiling is asked for again only from this frame
      // (Gpu::sequence): each request builds its whole key, shader code
      // included, and a driver that takes minutes a pipeline (the software
      // ray query stages) otherwise costs every frame that for each variant.
      std::map<uint32_t, uint64_t> retryAt;
      static constexpr uint64_t retryFrames = 16;
      bool supportsGuiding = true;
      bool supportsRoulette = true;
      bool preferFirstHit = true;
      bool splitDirect = false;          // the split direct pass: combined-mode variants
      bool supportsSplit = false;        // stage actually uses enableSplitLighting (opaque / splitDirect)
      bool supportsSplitPrimary = false; // stage uses primaryRole=1/2 when splitPrimary is enabled
      bool baseEarlyOut = false;         // the source's shadowEarlyOut specialization
      bool baseSeparateIndirect = false; // the source consumes the separate indirect pass
      uint32_t baseQueues = 0;           // variantLocalQueue | variantPeelQueue the source is compiled with
      bool baseNoSubsurface = false;     // the source's subsurfaceCapable=false specialization
      bool baseNoDisplacement = false;   // the source's displacementCapable=false specialization
      bool variants = true;              // selected through selectLightingPipeline: variants prewarmed
    };
    std::unordered_map<VkPipeline, LightingPipeline> lightingPipelines;
    // Variant key bits (selectedLightingKey). Sparse launch mode occupies the
    // two bits from variantSparseShift. variantNoPaint and variantNoSubsurface
    // compile paint and subsurface scattering out (scenes without either).
    enum VariantBit : uint32_t {
      variantSplit = 8,
      variantCombinedDirect = 16,
      variantProfile = 256,
      variantSeparateIndirect = 1024,
      variantEarlyOut = 8192,
      variantSparseShift = 14,
      variantNoPaint = 1u << 16,
      variantNoSubsurface = 1u << 17,
      // The split primary's two launches (pathtrace.comp primaryRole).
      variantPrimaryProducer = 1u << 18,
      variantPrimaryConsumer = 1u << 19,
      // A deferring wavefront shade kernel that leaves its local light
      // samples to the local kernel (pathtrace.comp wavefrontLocalQueue).
      variantLocalQueue = 1u << 20,
      // A painted wavefront shade kernel that takes its paint from the peel
      // kernel (pathtrace.comp wavefrontPeelQueue).
      variantPeelQueue = 1u << 21,
      // SCCR displacement compiled out (pathtrace.comp displacementCapable):
      // no displaced material in the scene, or displacement off.
      variantNoDisplacement = 1u << 22,
    };
    // The options the lighting pipelines were last configured with
    // (beginFrame): the settings the scene variants are prewarmed for.
    TraceOptions lightingOptions{};
    bool prewarmPending = false;               // a variant setting changed: prewarm after the frame's requests
    std::vector<VkPipeline> prewarmQueue;      // sources whose variants are still to be prewarmed
    bool backgroundLimited = false;            // frames are traced: fewer compiles ahead at a time
    bool prewarmConfigurationsPending = false; // defer cross-configuration prewarm until after first frame
    // On a SHARC-capable device the cache-querying stages are the only
    // lighting family (lightingStage): the query is gated per frame, the
    // registers are the same (168 measured) and the compiles halve.
    bool cachedStages = false;
    void querySharcSupport(); // sets sharc.stats.supported and cachedStages
    trace::Stage lightingStage(trace::Stage uncached) const;
    std::vector<LightingPipeline> deferredVariants; // sources whose variants follow the deferred batches
    // Compiles (or, prefetching, schedules) the source's variant for `key`.
    VkResult requestLightingVariant(LightingPipeline &source, uint32_t key, VkPipeline *out, bool prefetch);
    // Schedules the variants the scene can select for this source under the
    // current settings, so gameplay never waits for a compile: with and
    // without local lights, the small set, resampling, guiding and split
    // lighting.
    void prewarmLightingVariants(LightingPipeline &source, bool everyRole = false);
    struct RayProfile {
      std::unique_ptr<Buffer> counters, readback;
      bool pending = false;
      const char *path = std::getenv("REMIX_RAY_PROFILE");
    } rayProfile;
    // Path inspector (PathTracer::inspectPixel): the pixel's records, read
    // back like the ray profile.
    struct PathInspector {
      static constexpr uint32_t capacity = 256;
      std::unique_ptr<Buffer> records, readback;
      bool pending = false;
      int x = -1, y = -1;
      scene::Matrix camera{};
      uint32_t width = 0, height = 0;
      mutable std::mutex mutex;
      PathInspection last; // guarded by mutex
    } pathInspector;
    void beginPathInspector(VkCommandBuffer command, Frame &frame);
    void finishPathInspector(VkCommandBuffer command);
    void completePathInspector();
    void beginRayProfile(VkCommandBuffer command, Frame &frame);
    void finishRayProfile(VkCommandBuffer command);
    void completeRayProfile();
    struct PbrReuse {
      std::unique_ptr<Buffer> history[2], readback;
      uint32_t writeIndex = 0;
      uint64_t signature = 0;
      bool active = false, valid = false, pending = false, failed = false;
      const char *diagnostics = std::getenv("REMIX_PBR_REUSE_DIAGNOSTICS");
    } pbrReuse;
    void configurePbrReuse(VkCommandBuffer command, Frame &frame, const TraceOptions &options, uint64_t signature,
                           bool stable);
    void completePbrReuse();
    void finishPbrReuse(VkCommandBuffer command);
    bool localFirstHitActive = false;
    bool decalMaterialsActive = false;
    bool subsurfaceActive = false; // a subsurface material in the frame, subsurface scattering on
    // variantNoPaint | variantNoSubsurface | variantNoDisplacement: what the lighting stages compile out.
    uint32_t leanLighting = 0;
    trace::LeanPolicy leanPolicy;
    bool shadowEarlyOutActive = false; // rtx.native.pathtrace.shadowEarlyOut
    bool localIlluminationActive = false;
    bool localResamplingActive = false;
    bool localAngularActive = false;
    bool localGuidingActive = false;
    bool rouletteActive = false, rouletteFailed = false;
    // sparse: the launch of the opaque pass under sparse rendering (1 the
    // selected pixels, 2 the others); null until that variant has compiled.
    // primaryRole: the split primary's producer (1) or consumer (2), also
    // null until compiled.
    // `general`: the source as it is compiled will do where it has all the
    // scene needs; its lean variant is not asked for (a launch over few
    // pixels, or one that only stands in for others still compiling).
    VkPipeline selectLightingPipeline(VkPipeline pipeline, bool combinedDirect = false, bool separateIndirect = false,
                                      uint32_t sparse = 0, uint32_t primaryRole = 0, bool general = false);
    void forgetLightingPipeline(VkPipeline pipeline);
    VkShaderModule shaders[3] = {};
    VkQueryPool compaction = VK_NULL_HANDLE, timestamps = VK_NULL_HANDLE;
    uint32_t compactionCapacity = 0; // queries in `compaction`
    uint32_t timestampBits = 0;
    const char *stageProfile = std::getenv("REMIX_STACK_PROFILE");
    const char *stateProfile = stageProfile ? std::getenv("REMIX_TRACE_STATE") : nullptr;
    uint32_t selectedLightingKey = 0;
    // The selected pipeline's per-dispatch switches and layout (bindTrace).
    uint32_t selectedFeatures = trace::detail::defaultFeatures;
    VkPipelineLayout selectedLayout = VK_NULL_HANDLE;
    void bindTrace(VkCommandBuffer command, VkPipeline pipeline, VkPipelineLayout pipelineLayout, uint32_t features);
    // Binds the pipeline selectLightingPipeline just returned.
    void bindSelected(VkCommandBuffer command, VkPipeline pipeline) {
      bindTrace(command, pipeline, selectedLayout, selectedFeatures);
    }
    std::string traceState;
    // The tables every ray and light sample reads (surface table, light tree
    // and emitters, potentially visible light table, frame constants) are
    // kept in device memory and filled through staging copies of what
    // changed. In host-visible memory, which is system RAM on discrete GPUs,
    // each read crosses the bus: slower on average and by a different amount
    // every frame. REMIX_DEVICE_LOCAL_SCENE=0 keeps the host placement for
    // comparison.
    bool deviceLocalScene = [] {
      const auto *value = std::getenv("REMIX_DEVICE_LOCAL_SCENE");
      return !value || std::strcmp(value, "0") != 0;
    }();
    std::unique_ptr<Buffer> tableUpload;
    // What this slot's device-local surface table holds: only the blocks
    // that differ from it are copied again.
    std::vector<uint8_t> tableShadow;
    // Diagnostic replay must measure fresh lighting even after a static view
    // converges. Keep camera/history/cache contents intact and only bypass the
    // final-image reuse shortcut. Ordinary rendering retains that shortcut.
    const bool profileEveryFrame = [] {
      const char *value = std::getenv("REMIX_PROFILE_EVERY_FRAME");
      return value && std::strcmp(value, "1") == 0;
    }();
    bool timingPending = false, imagesInitialized = false;
    uint32_t debugView = 0;
    bool falseColorView = false; // the debug view in false colour: shown without the tone curve
    PathTracer::DisplayOutput display;
    VkExtent2D extent = {}, displayExtent = {};
    VkRenderPass displayPass{};
    VkFormat displayDepthFormat{};
    VkImageView displayDepth{};
    std::shared_ptr<upscale::Ngx> ngx;
    upscale::Mode requestedUpscaler = upscale::Mode::Off;
    upscale::Backend requestedBackend = upscale::Backend::Native;
    bool rrRequested = true;
    // Ray Reconstruction's requested model (true: CNN) and preset (0: the
    // model's own; else NGX's 1-6), the preset created and why the requested
    // model is not the loaded one.
    bool rrCnnRequested = false;
    uint32_t rrPresetRequested = 0, rrPresetCreated = 0;
    std::string rrModelNote;
    uint32_t failedBackends = 0;
    uint64_t reconstructionFailures = 0, reconstructedFrames = 0, reconstructionResets = 0;
    uint32_t reconstructionWarmFrames = 0;
    bool rrActive() const { return upscaler && upscaler->statistics().backend == upscale::Backend::DlssRr; }
    TraceOptions effectiveOptions(TraceOptions options) const;
    upscale::Backend selectBackend() const;
    uint32_t fsrQuality = 1;
    std::unique_ptr<upscale::Renderer> upscaler;
    std::unique_ptr<upscale::NeuralUplift> neuralUplift;
    std::unique_ptr<Image> tonemapTarget, tonemapDepth;
    VkRenderPass tonemapPass = VK_NULL_HANDLE;
    VkFramebuffer tonemapFramebuffer = VK_NULL_HANDLE;
    VkPipeline tonemapComposite[2] = {};
    VkDescriptorSetLayout blitSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool blitPool = VK_NULL_HANDLE;
    VkDescriptorSet blitSet = VK_NULL_HANDLE;
    VkPipelineLayout blitLayout = VK_NULL_HANDLE;
    VkPipeline blitPipeline = VK_NULL_HANDLE;
    VkShaderModule blitFragModule = VK_NULL_HANDLE;
    bool neuralUpliftRan = false, neuralUpliftValid = false;
    std::unique_ptr<Image> depthImage(VkFormat format, VkExtent2D size = {});
    void createTonemapAndBlit(VkRenderPass pass, VkFormat depthFormat);
    void destroyTonemapAndBlit();
    TraceOptions currentTraceOptions{};
    std::string fsrFailure;
    void createTarget();
    std::unique_ptr<Image> world, transmission, sky;
    std::unique_ptr<postfx::Renderer> postFallback;
    postfx::Renderer *postProcessing = nullptr;
    // TraceOptions::motionBlur: made by the first frame that asks for it.
    std::unique_ptr<postfx::MotionBlur> motionBlur;
    uint32_t motionBlurFrame = 0;
    bool retainPostExposure = false;
    VkDescriptorSetLayout postSetLayout{};
    using PrimaryDraw = trace::PrimaryDraw;
    struct PrimaryPush {
      scene::Matrix model;
      float jitter[2] = {};
      uint32_t surfaceIndex = 0, stableDepth = 0;
      std::array<float, 4> reverseDepth{};
      // The geometry pass of TraceOptions::lightingScale (x > 0): the texture
      // footprint's scale and the pass's size, in place of the frame's.
      std::array<float, 4> geometry{};
    };
    static_assert(sizeof(PrimaryPush) == 112);
    std::array<float, 4> primaryReverseDepth{};
    // The frame's primary draws (the frame tables' static prefix, then the rest).
    size_t primaryCount() const { return tables.primaryCount(); }
    const PrimaryDraw &primaryDraw(size_t i) const { return tables.primary(i); }
    // gbuffer.cpp createPrimary: position, normal, albedo, previous position,
    // stable depth, emission, PBR, SCCR relief record (primaryRelief).
    std::unique_ptr<Image> primary[8];
    // Render resolution, written by the primary surface replacement pass: the
    // effects of the view a screen or portal shows at each pixel (saturation,
    // contrast, tint and chromatic aberration; packed as upscale.frag reads
    // them), 0 elsewhere. The final composite applies them
    // (remixapi_MaterialInfoViewEffectsEXT).
    std::unique_ptr<Image> viewEffects;
    bool viewEffectsValid = false;
    VkRenderPass primaryPass[2] = {};
    VkFramebuffer primaryFramebuffer[2] = {};
    // TraceOptions::lightingScale: the G-buffer at the upscaler's render size
    // (position, normal, albedo, previous position, emission, PBR, relief;
    // pass 0's render pass and pipeline), while `extent` and everything
    // traced are 1/scale of it. Null and zero without.
    std::unique_ptr<Image> geometry[7];
    VkFramebuffer geometryFramebuffer = {};
    // The lighting's G-buffer is then the geometry's, one pixel of every
    // scale x scale taken (a nearest blit), where the formats can be blitted;
    // otherwise it is rasterized as well.
    bool geometryPick = false;
    bool pickPrimary = true; // not with lightingScaleDebug 5
    VkExtent2D geometryExtent = {};
    float geometryJitter[2] = {};
    uint32_t lightingScaleRequested = 1;
    // 0, 1: the G-buffer's and the stable depth's; 2: the G-buffer's for
    // backdrop portals (remixapi_InstanceInfoBackdropEXT).
    // 0: the G-buffer, 1: the stable depth, 2: backdrop portals' depth; the
    // G-buffer with depth tested before shading: 3: surfaces that discard
    // nowhere, 4: the depth of those that may, 5: their shading at that depth.
    VkPipeline primaryPipeline[6] = {};
    VkPipelineLayout primaryLayout{};
    bool primaryInitialized = false;
    void createPrimary(VkFormat depthFormat, VkImageView depthView);
    void destroyPrimary();
    void recordPrimary(VkCommandBuffer command, bool rasterPrimary);
    // Large primary passes record secondary command buffers on the workers:
    // one transient pool per task and frame slot, reset after the slot's fence.
    struct PrimaryRecording {
      std::vector<VkCommandPool> pools;
      std::vector<VkCommandBuffer> buffers; // two per pool: primary passes 0 and 1
      VkCommandBuffer viewModel[2] = {};    // the view model's draws (from the first pool)
      VkCommandBuffer backdrop = {};        // the G-buffer's portals and backdrop (from the first pool)
      bool reset = false;                   // pools reset for this frame
    } primaryRecording;
    void destroyPrimaryRecording(PrimaryRecording &recording);
    VkRenderPass skyPass{};
    // The NUMOS sky (sky/renderer.h), created when first enabled. `skyReady`:
    // it has outputs from an earlier frame; `skyApplied`: this frame's sky
    // and sun are NUMOS's; `skyActive`: its work for this frame is recorded.
    std::shared_ptr<sky::Renderer> numosSky;
    config::SkySettings skySettings;
    config::SkyControl skyControl;
    // The sky's last frame, for the API's thread.
    mutable std::mutex skyStateMutex;
    config::SkyState skyState;
    // skyFailure: the error that stopped the sky (it stays off until the
    // sky settings change).
    std::string skyUnavailable, skyReason, skyFailure;
    bool skyReady = false, skyApplied = false, skyActive = false;
    // The convolution bloom's sky mask (postfx::SkyMask): whether the last
    // traced frame's sky is NUMOS's (its composite drew it, with the sun's
    // disc), and that frame's camera rays (Frame::inverseCameraRelative).
    bool skyComposited = false;
    scene::Matrix skyMaskCamera{};
    VkFramebuffer skyFramebuffer{};
    uint32_t queueFamily{};
    std::unique_ptr<denoise::Renderer> denoiser;
    VkPipeline temporalCompute{}, confidenceCompute{};
    VkPipelineLayout temporalLayout{};
    // The world's up axis for volumetricUpAxis Auto.
    scene::UpAxisDetector upAxis;
    uint64_t shadowFrames = 0, shadowResets = 0;
    bool sigmaCapable = false, localCapable[2] = {};
    bool postSigma = false, postSigmaRequested = false;
    bool localSeen = false, postLocal = false, postLocalRequested = false;
    // Emissive (surface) lights were present: only then is local lighting
    // split by family or into a separate pass (API "torch" lights alone use
    // the combined local signal).
    uint32_t emissiveHold = 0; // frames the emissive estimator outlasts the last emissive light
    bool postLocalDenoise = false, postLocalDenoiseRequested = false;

    float previousLocalIntensity = 0, previousLocalRange = 0;
    uint32_t previousLocalAdaptive = 0, localResponsiveFrames = 0;
    bool previousLocalBlueNoise = false;
    float previousSun[9] = {}, pendingSun[9] = {};
    std::unique_ptr<Buffer> blueNoise;
    bool blueNoiseFailed = false;
    void configureBlueNoise(VkCommandBuffer command, Frame &frame, const TraceOptions &options);
    bool postReblur = false, postTaa = false, postAttempted = false, rendered = false;
    std::string postFailure;
    remixapi_DenoisingCapabilitiesEXT postCapabilities{};
    scene::TemporalHistory history;
    using VertexHistory = scene::TemporalTable<std::shared_ptr<Buffer>>;
    VertexHistory previousVertices, pendingVertices, retiredPreviousVertices;
    scene::Matrix previousCamera{}, pendingCamera{}, previousView{}, previousProjection{}, pendingProjection{};
    float previousJitter[2] = {};
    PathTracer::FrameGenerationInputs frameGeneration; // of the frame being prepared
    denoise::Frame temporalFrame{};
    uint32_t previousSeed{};
    std::chrono::steady_clock::time_point previousTime{}, pendingTime{};
    uint64_t historyResets = 0, denoisedFrames = 0, postPeakMemory = 0;
    std::vector<std::shared_ptr<Arena>> arenas;
    std::unique_ptr<Buffer> scratch, table, uniform, sheetMaterials;
    scene::LightBvh lightBvh;
    // prepareScene's light input, gathered as it changes, and its scratch: the
    // sphere lights and what changed in it.
    scene::LightGather lightGather;
    std::vector<scene::SphereLight> sphereInput;
    scene::LightBvh::InputChanges lightChanges, familyChanges;
    scene::LightVisibility lightVisibility;
    std::unique_ptr<Buffer> visibilityNodes, visibilityLeaves, visibilityTable;
    uint64_t visibilityPartitionVersion = 0, visibilityTableVersion = 0;
    // remixapi_InstanceInfoCameraCullingEXT: the partition's nodes and the
    // leaves the camera sees (a bit per leaf), replaced when the partition or
    // the camera's cluster changes; shared by the frame slots like the above.
    struct CameraCulling {
      std::unique_ptr<Buffer> nodes, leaves;
      uint64_t nodesVersion = 0, leavesVersion = 0;    // partition versions held (0: none)
      int32_t leavesClusters[2] = {-1, -1};            // the clusters whose united set `leaves` holds
      uint64_t lastVersion = 0;                        // previous traced frame: partition and
      int32_t lastCluster = -1;                        // camera cluster
      uint32_t visibleClusters = 0, visibleLeaves = 0; // of `leaves`
      remixapi_CameraCullingStatisticsEXT statistics{.structSize = sizeof(remixapi_CameraCullingStatisticsEXT)};
    } cameraCulling;
    ScreenCameras lastScreenCameras = {};  // the previous traced frame's (Frame::screenCameras flag 2)
    scene::RayPortals lastRayPortals = {}; // the previous traced frame's (Frame::rayPortals flag 2)
    // Sets the frame's camera culling constants; uploads what they refer to.
    void configureCameraCulling(VkCommandBuffer command, Frame &frame, const TraceOptions &options,
                                const RasterRenderer &resources);
    // remixapi_LocalLightSetStatisticsEXT: table uploads; instances with
    // emitters this frame; CPU time of the frame's light update (hierarchies
    // and visibility table), last and longest of the last 300 to 600 frames.
    uint64_t visibilityTableUploads = 0;
    uint32_t emittingInstances = 0, dynamicEmittingInstances = 0;
    double lightUpdateMilliseconds = 0, lightUpdatePeak[2] = {};
    uint32_t lightUpdatePeakFrames = 0;
    scene::EmissionHistory emissionHistory;
    scene::LightBvh torchBvh, emissiveBvh;
    std::unique_ptr<Buffer> torchNodes, torchEmitters, emissiveNodes, emissiveEmitters;
    uint64_t previousFamilyGeneration[2] = {};
    uint32_t familyResponsive[2] = {};
    bool splitLightingActive = false, postSplit = false, postSplitRequested = false;
    bool postCombinedDirect = false;
    std::unique_ptr<Buffer> lightNodes, lightEmitters;
    std::unique_ptr<Buffer> movedLights; // this frame's scene::LightBvh::moved()
    // This frame's scene::FlowVolume cells, device-local (the march reads
    // them many times a pixel), and the version of it they hold: swapped per
    // frame slot, copied in only when the slot's is not the volume's.
    std::unique_ptr<Buffer> flowCells;
    // The volumes this frame slot traces, whose bricks may lie in buffers that
    // Flow writes again once nobody holds them.
    std::array<std::shared_ptr<const scene::FlowVolume>, 3> flowVolumes;
    std::vector<uint32_t> flowMaps; // scratch
    uint64_t flowCellsVersion = ~0ull;
    // The IES profiles (NativeResources::iesProfiles) the buffer holds.
    std::shared_ptr<const std::vector<float>> iesUploaded;
    std::shared_ptr<Buffer> iesBuffer;
    std::unique_ptr<Buffer> lightCookies; // this frame's cookie table (Frame::lightCookies)
    uint64_t lightBufferGeneration = 0, torchBufferGeneration = 0, emissiveBufferGeneration = 0;
    // The hierarchy (LightBvh::instance) each slot's buffers hold; with the
    // generation above, what an upload of only the changes builds on.
    uint64_t lightBufferInstance = 0, torchBufferInstance = 0, emissiveBufferInstance = 0;
    scene::LightBvh::Ranges changedEmitters, changedNodes; // upload scratch
    std::vector<uint8_t> lightUploadPacking;
    struct LightGuiding {
      static constexpr uint32_t capacity = 131072; // 16-byte units, two per cell (light_guiding.glsl)
      // Behind each bank's slots and counters: a rebuilt tree's leaf remap
      // (LightBvh::leafRemap), written into the read bank for one frame.
      static constexpr uint32_t remapCapacity = 1u << 18;
      std::vector<uint32_t> pendingRemap;
      std::unique_ptr<Buffer> history[2], readback;
      uint32_t writeIndex = 0;
      bool valid = false, pending = false, attempted = false, pipelineFailed = false;
      uint64_t generation = 0;
      float range = 0, cellSize = 2;
      bool resampled = false;
      bool split = false;
      remixapi_LocalLightGuidingStatisticsEXT stats{.structSize = sizeof(remixapi_LocalLightGuidingStatisticsEXT)};
    } lightGuiding;
    void configureLightGuiding(Frame &frame, const TraceOptions &options);
    // Sky guiding (sky_guiding.cpp): per world cell and facing, a histogram
    // of the directions its first-surface sky rays found the sky in, trained
    // this frame and read the next (two banks, like lightGuiding).
    struct SkyGuiding {
      static constexpr uint32_t capacity = 16384, stride = 68; // words per slot: key, total, 2 reserved, 64 bins
      std::unique_ptr<Buffer> history[2];
      uint32_t writeIndex = 0;
      bool valid = false, attempted = false, active = false;
      float cellSize = 0;
    } skyGuiding;
    void configureSkyGuiding(Frame &frame, const TraceOptions &options);
    void beginSkyGuiding(VkCommandBuffer command);
    // ReSTIR DI (restir.cpp, restir.glsl).
    struct Restir {
      VkPipeline initial = VK_NULL_HANDLE, spatial = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> current, history[2], remap;
      uint32_t writeIndex = 0, width = 0, height = 0;
      bool historyValid = false, active = false;
      // Emitter identities of the previous frame, for the index remap.
      std::vector<std::pair<uint64_t, uint32_t>> keys;
    } restir;
    void configureRestir(Frame &frame, const TraceOptions &options, VkExtent2D extent);
    // Local occlusion probes (restir.cpp; pathtrace.comp, localOcclusionConfidence):
    // last frame's and this frame's, ping-pong.
    struct LocalProbes {
      std::unique_ptr<Buffer> buffers[2];
      uint32_t writeIndex = 0, width = 0, height = 0;
      bool valid = false;
    } localProbes;
    void configureLocalProbes(Frame &frame, const TraceOptions &options, VkExtent2D extent);
    // Presampled light pools per world cell (regir.cpp, regir.glsl).
    struct Regir {
      static constexpr uint32_t capacity = 1u << 15, slots = 64;
      VkPipeline presample = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> cells[2], pool;
      uint32_t writeIndex = 0;
      bool valid = false, active = false, pipelineFailed = false;
    } regir;
    void configureRegir(Frame &frame, const TraceOptions &options);
    // OpenXR eye visibility (xr_eyes.cpp): a camera ray per eye pixel after
    // the cache's update, for the eye resolve's disocclusions.
    struct XrEyePass {
      VkPipeline pipeline = VK_NULL_HANDLE;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> texels;
      PathTracer::XrEyes request;
      PathTracer::XrEyeTrace traced;
      uint32_t slot = 0;
      bool pipelineFailed = false;
    } xrEyes;
    SurfacePaint surfacePaint;   // setSurfacePaint, until the frame it is for
    bool surfacePainted = false; // the last traced frame shows paint
    void recordXrEyes(VkCommandBuffer command);
    // Sparse rendering (sparse.cpp): this frame's selected pixels, listed by
    // a compaction pass for the indirect launch of the opaque lighting pass.
    struct Sparse {
      VkPipeline compact = VK_NULL_HANDLE, arguments = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> list, count;
      bool active = false, pipelineFailed = false;
      // Launched sparse this frame (both opaque variants had compiled).
      bool launched = false;
      float rate = 1;         // selected share of the pixels this frame
      float launchedRate = 1; // the share last launched with (1: dense)
      const char *inactiveReason = "not requested";
    } sparse;
    void configureSparse(VkCommandBuffer command, Frame &frame, const TraceOptions &options, VkExtent2D extent);
    // Sheet tiles (sheet_tiles.cpp, TraceOptions::sheetTiles): the screen's
    // 8x8 tiles sorted by whether they have a sheet, as indirect dispatches
    // of the sheet passes and of the plain composition (the composition
    // stage without the sheets' code), for its layout without and with the
    // denoiser.
    struct SheetTilesState {
      VkPipeline classify = VK_NULL_HANDLE, plain = VK_NULL_HANDLE, plainTemporal = VK_NULL_HANDLE;
      // The front composition (SINGLE_FRONT_PASS): the sheet tiles' pixels with one sheet.
      VkPipeline front = VK_NULL_HANDLE, frontTemporal = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> buffer; // SheetTiles: the three dispatches, then the tiles and the layered tiles
      bool active = false, pipelineFailed = false;
      int error = 0; // what the pipelines failed with
      const char *inactiveReason = "not requested";
    } sheetTiles;
    void configureSheetTiles(Frame &frame, const TraceOptions &options, VkExtent2D extent, bool temporal);
    void recordSheetTiles(VkCommandBuffer command, VkExtent2D extent);
    // The plain composition's pipeline for the composition's layout.
    VkPipeline plainComposition(bool temporal) const { return temporal ? sheetTiles.plainTemporal : sheetTiles.plain; }
    VkPipeline frontComposition(bool temporal) const { return temporal ? sheetTiles.frontTemporal : sheetTiles.front; }
    // Volumetrics (volume.cpp): the medium's scattered light in nested
    // world-space grids, one buffer for every level's cells.
    struct Volume {
      VkPipeline update = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> cells;
      bool active = false, pipelineFailed = false;
      bool valid = false; // the cells belong to `eye` and the sizes below
      uint32_t cellsPerSide = 0, levels = 0, counter = 0;
      uint64_t frames = 0, overlaysAt = 0; // frames so far, and the last that lit cells for overlays
      trace::VolumeLight light;            // the sun and sky the cells were lit by
      float cellUnits = 0, eye[3] = {};
      // This frame's lit cells (0: none; the sizes above are theirs): Flow's smoke
      // reads them (Frame::flowLight).
      uint64_t lightAddress = 0;
      VkDeviceSize bytes = 0; // requested size of `cells`
      const char *inactiveReason = "not requested";
      // Raster fog's glow (volume_policy.h rasterGlowFrame): the update
      // pass's threads (0: the traced medium's) and the header uploaded;
      // `cells` holds the maps. The emissive clusters are those of the light
      // tree at glowClustersInstance / Generation.
      uint32_t glowThreads = 0;
      // LIT sprite overlays under raster fog: their cells, lit by the same
      // pass in a second dispatch (spriteThreads, 0: none) that sees the
      // frame's volume fields as `spriteFields` (raster fog's own, `fogFields`,
      // put back after it). recordVolume swaps them in the frame's buffer.
      std::unique_ptr<Buffer> spriteCells;
      VkDeviceSize spriteBytes = 0;
      bool spriteValid = false;
      uint32_t spriteThreads = 0;
      uint8_t spriteFields[128] = {}, fogFields[128] = {};
      float spriteScales[4] = {}, fogScales[4] = {};
      trace::RasterGlowHeader glowHeader;
      std::vector<std::pair<float, uint32_t>> glowScratch;
      std::vector<trace::RasterGlowCluster> glowClusters;
      uint64_t glowClustersInstance = 0, glowClustersGeneration = ~0ull;
      // Raster fog noise (trace::rasterFogNoise): the wind's offset so far
      // (world units), the warp field's drift (its cells) and when they last
      // moved.
      double noiseWind[3] = {}, noiseWarp = 0;
      std::chrono::steady_clock::time_point noiseTime{};
    } volume;
    // litOverlays: the frame draws LIT sprite overlays, which the cells light
    // whether or not a medium is marched.
    void configureVolume(VkCommandBuffer command, Frame &frame, const TraceOptions &options, bool litOverlays);
    void recordVolume(VkCommandBuffer command);
    // Waves on the water near the camera (water.cpp).
    struct Water {
      struct Body {
        std::unique_ptr<Buffer> cells; // a WaterField and its windows (water_waves.glsl)
        uint64_t generation = 0;       // scene::WaterBody's it holds
        bool valid = false;            // its last frame's waves can go on
        bool meshed = false;           // its mesh was placed on them this frame
        float cell = 0;
        int32_t windows[4][2] = {};
        uint32_t idle = 0; // frames unused
        float fetch = 0;   // how much of the wind's waves its size allows
        bool shore = false, charted = false; // beaches have waves; their map is made
      };
      VkPipelineLayout layout = VK_NULL_HANDLE;
      VkPipeline simulate = VK_NULL_HANDLE;
      std::array<Body, scene::waterSlots> bodies;
      scene::WaterFrame wanted; // this frame's
      bool failed = false, running = false;
      uint32_t steps = 0;
      uint64_t frames = 0, lastBlast = 0;
      float shoreClock = 0; // seconds (the waves on beaches)
      VkDeviceAddress field = 0; // the last simulated frame's Frame::waterField
      std::chrono::steady_clock::time_point time{};
    } water;
    scene::WaterBodies waterBodies; // prepareScene's thread
    // Blood on the scene's surfaces (blood.cpp).
    struct Blood {
      struct Tile {
        std::shared_ptr<Buffer> cells; // two states (blood.comp)
        uint32_t which = 0;            // the state that holds it
        bool baked = false;            // its textures show something of it
        double looked = 0;             // when it last stepped
        double painted = 0;            // when they were last written
        uint32_t torn = 0;
        bool stale = true;             // it changed since
        float fade = 1;
      };
      VkPipelineLayout layout = VK_NULL_HANDLE;
      VkPipeline simulate = VK_NULL_HANDLE;
      bool failed = false;
      std::unordered_map<uint64_t, Tile> tiles; // by scene::BloodTile's serial
      std::unique_ptr<Buffer> texels;
      std::shared_ptr<Buffer> fliers;
      scene::BloodFrame wanted; // this frame's
      std::unordered_map<uint64_t, double> ran; // when each group of tiles last did (BloodTile::group)
      uint64_t taken = 0, changes = 0;
      uint32_t ticks = 0; // steps taken in all
      // This frame slot's: what the GPU found of which tiles (swapFrame).
      std::unique_ptr<Buffer> reports;
      std::vector<uint64_t> reported;
    } blood;
    scene::BloodPatches bloodPatches; // prepareScene's thread
    bool bloodPipeline();
    void prepareBlood(VkCommandBuffer command);
    void completeBlood();
    void recordBlood(VkCommandBuffer command, const TraceOptions &options, const RasterRenderer &resources);
    bool waterPipeline();
    VkDeviceAddress waterMeshField(uint32_t slot, bool spray);
    bool configureWater(VkCommandBuffer command, Frame &frame, const TraceOptions &options,
                        const RasterRenderer &resources);
    void recordWater(VkCommandBuffer command);
    void recordSparse(VkCommandBuffer command, VkExtent2D extent);
    // Per-frame radiance cache from sparse paths (orca.cpp, orca.glsl).
    struct Orca {
      static constexpr uint32_t capacity = 1u << 18;
      VkPipeline sparse = VK_NULL_HANDLE;
      std::unique_ptr<Buffer> table;
      bool active = false, pipelineFailed = false;
      uint32_t tile = 4;
    } orca;
    void configureOrca(Frame &frame, const TraceOptions &options);
    void recordOrca(VkCommandBuffer command, VkExtent2D extent);
    void recordRegir(VkCommandBuffer command);
    void recordRestir(VkCommandBuffer command, VkExtent2D extent);
    void beginLightGuiding(VkCommandBuffer command);
    void finishLightGuiding(VkCommandBuffer command);
    void completeLightGuiding();
    std::vector<std::unique_ptr<Buffer>> uploads;
    // One mapped staging buffer per frame slot, filled front to back by
    // upload(). Reset once the slot's fence has completed (complete()).
    struct Staging {
      std::unique_ptr<Buffer> buffer;
      VkDeviceSize used = 0;
    } staging;
    VkDeviceSize stage(const void *data, size_t size);
    std::vector<std::shared_ptr<Accel>> retired;
    struct GeometryGroup {
      uint32_t surface = 0, count = 0;
      VkDeviceSize indices = 0, triangleMap = 0;
      bool opaque = false;
      // Opacity micromap: the content offset of this group's micromap index
      // per triangle (0: none), and its stored triangles per subdivision level.
      VkDeviceSize micromapIndices = 0;
      std::array<uint32_t, scene::OpacityMicromap::maxLevel + 1> micromapUsage{};
    };
    struct Geometry {
      std::unique_ptr<Buffer> input;
      std::vector<VkAccelerationStructureGeometryKHR> geometries;
      std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
      std::vector<uint32_t> counts;
      std::vector<VkDeviceSize> indexOffsets;
      std::vector<GeometryGroup> groups;
      std::shared_ptr<Accel> accel;
      // Opacity micromap of the groups with micromapIndices, and what their
      // geometries' pNext chains point to.
      std::shared_ptr<Micromap> micromap;
      uint64_t micromapHash = 0;
      std::vector<VkAccelerationStructureTrianglesOpacityMicromapEXT> micromapGeometries;
      std::vector<std::vector<VkMicromapUsageEXT>> micromapUsage;
      uint64_t fingerprint = 0, revision = 0;
      uint64_t topologyHash = 0; // GeometryScratch::topologyHash of input
      float diagonal = 0;
      std::array<float, 3> buildLow{}, buildHigh{};
      uint32_t refits = 0;
      bool deform = false, pending = true, update = false;
      // SCCR shell data (scene/relief_shell.h) of a static geometry, per
      // surface: sized while shell tracing is on once a displaced draw uses it
      // (requestShells), an entry of shellCache once built; and each surface's
      // cache key, worked out once.
      std::vector<std::shared_ptr<scene::shell::Cache::Entry>> shells;
      std::vector<scene::shell::Key> shellKeys;
      VkAccelerationStructureBuildSizesInfoKHR sizes = {
          .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    };
    struct MeshView {
      std::weak_ptr<scene::Mesh> owner;
      std::shared_ptr<const scene::MeshUpdateStream> updateStream;
      std::shared_ptr<Geometry> geometry;
      std::vector<std::shared_ptr<Buffer>> vertices;
      std::vector<scene::Matrix> bones;
      std::vector<uint64_t> attributeHashes; // GeometryScratch::attributeHashes of vertices
      std::vector<uint64_t> normalHashes;    // GeometryScratch::normalHashes of vertices
      // Software: a deforming view's BLAS tree, kept for refits (convertMesh).
      std::shared_ptr<trace::software::BottomBuilder> softwareBuilder;
      uint64_t fingerprint = 0, lastUse = 0;
      uint64_t contentDigest = 0; // REMIX_FRAME_DIGEST only: hash of the uploaded data.
      // GPU skinning (commitSkin), per surface: the bind pose as shading
      // vertices, blend weights and indices, uploaded at a CPU conversion of
      // skinMesh; where its positions sit in the BLAS input, and its size.
      std::weak_ptr<scene::Mesh> skinMesh;
      std::vector<std::shared_ptr<Buffer>> skinSource, skinWeights, skinIndices;
      std::vector<VkDeviceSize> skinOffsets;
      std::vector<uint32_t> skinCounts, skinBonesPerVertex;
      VkDeviceSize skinInputBytes = 0;
    };
    // CPU half of a mesh view conversion: skinning, BLAS input assembly and
    // content hashes. Independent per view, so conversions run on workers.
    struct GeometryScratch {
      std::string content;
      std::vector<std::vector<TraceVertex>> shading;
      std::vector<VkDeviceSize> vertexOffsets, indexOffsets;
      std::vector<uint32_t> counts, vertexCounts;
      std::vector<GeometryGroup> groups;
      // Hashes combine per-part hashes; each input byte is hashed once.
      std::vector<uint64_t> shadingHashes;  // Per surface: positions, attributes and normals
      std::vector<uint64_t> positionHashes; // Per surface: scene::fastHash of BLAS positions
      // Per surface: texture coordinates and colors. With topologyHash (every
      // content byte except positions), they decide a delta upload.
      std::vector<uint64_t> attributeHashes;
      // Per surface: normals. Unchanged normals are not uploaded by a delta.
      std::vector<uint64_t> normalHashes;
      uint64_t contentHash = 0;                           // topologyHash and positionHashes
      std::vector<float> attributeScratch, normalScratch; // Per-surface gathers, reused
      uint64_t topologyHash = 0;
      float low[3] = {}, high[3] = {};
      // Every surface's opacity micromap, concatenated (micromapIndices refer
      // to these triangles), and the identity of both.
      std::vector<uint8_t> micromapData;
      std::vector<scene::OpacityMicromap::Triangle> micromapTriangles;
      uint64_t micromapHash = 0;
      // MeshConversion::software: the BLAS, built by the conversion, and
      // whether that was a refit.
      trace::software::Structure bottom;
      bool bottomRefitted = false;
      size_t bytes() const {
        size_t size = content.capacity() + shading.capacity() * sizeof(std::vector<TraceVertex>) +
                      (vertexOffsets.capacity() + indexOffsets.capacity()) * sizeof(VkDeviceSize) +
                      (counts.capacity() + vertexCounts.capacity()) * sizeof(uint32_t) +
                      groups.capacity() * sizeof(GeometryGroup) +
                      (shadingHashes.capacity() + positionHashes.capacity() + attributeHashes.capacity() +
                       normalHashes.capacity()) *
                          sizeof(uint64_t) +
                      (attributeScratch.capacity() + normalScratch.capacity()) * sizeof(float) +
                      micromapData.capacity() + micromapTriangles.capacity() * sizeof(scene::OpacityMicromap::Triangle);
        for (const auto &vertices : shading)
          size += vertices.capacity() * sizeof(TraceVertex);
        return size;
      }
    };
    // A view that needs new geometry this frame (meshView), between its CPU
    // conversion (convertMesh, any thread) and its GPU upload (commitMesh).
    struct MeshConversion {
      MeshView *view = nullptr;
      const scene::Draw *draw = nullptr;
      const scene::OpacityPartition *const *partitions = nullptr;
      std::string opaque;
      bool skinned = false, streaming = false, deform = false;
      // Only the bones moved and the bind pose is uploaded: skinned on the
      // GPU (commitSkin), with no CPU geometry.
      bool gpuSkin = false;
      // PathTracer::Gpu::software: convertMesh also builds data.bottom.
      bool software = false;
      // The view's mesh, unchanged since its last conversion, with other bones.
      bool bonesOnly = false;
      std::shared_ptr<Geometry> previousGeometry;
      GeometryScratch data;
    };
    // Finds the draw's view. When it needs new geometry, prepares conversion
    // (view state updated as the serial path does) and returns true.
    MeshView &meshView(const scene::Draw &draw, const scene::OpacityPartition *const *partitions, size_t partitionCount,
                       MeshConversion &conversion, bool &convert);
    struct InstanceView {
      MeshView *view = nullptr;
      int32_t conversion = -1; // index into conversions, or -1
    };
    std::vector<InstanceView> instanceViews;
    std::vector<const scene::OpacityPartition *> partitionStorage;
    // Read-only: the view meshView would return unchanged for a draw that is
    // not streamed (no lineage transfer) and needs no conversion, else null.
    // Safe to run concurrently; marks the view used this frame.
    MeshView *findView(const scene::Draw &draw, const scene::OpacityPartition *const *partitions,
                       size_t partitionCount);
    std::vector<size_t> partitionOffsets;
    static void convertMesh(MeshConversion &conversion);
    // Creates the micromap of a conversion's BLAS input (built by buildBottom).
    std::shared_ptr<Micromap> micromap(VkCommandBuffer command, const GeometryScratch &data);
    void commitMesh(VkCommandBuffer command, MeshConversion &conversion);
    // SCCR shell tracing (geometry.cpp): the cache of built shell data, the
    // surfaces each queued build is for, and this frame's settings.
    scene::shell::Cache shellCache;
    struct ShellSource {
      std::weak_ptr<scene::Surface> surface;
      std::vector<std::pair<std::weak_ptr<Geometry>, uint32_t>> targets;
    };
    std::unordered_map<scene::shell::Key, ShellSource, scene::shell::KeyHash> shellSources;
    bool shellActive = false;
    float shellWeld = 0;
    uint64_t shellFrame = 0, shellTriangles = 1;
    uint64_t shellCountedVersion = 0;
    uint32_t shellPrefixSurfaces = 0, shellPrefixReady = 0;
    // Once per frame before the tables: settings, and everything dropped when
    // shell tracing stops or the weld tolerance changes.
    void configureShells(const TraceOptions &options);
    // From resolveViews: finds or queues the shell data of every displaced
    // surface on static geometry, then builds queued meshes within the
    // frame's triangle budget on the workers and uploads them.
    void requestShells(const std::vector<scene::TraceFrame::InstanceList::ConstSpan> &instances,
                       const std::vector<const MeshView *> &views);
    void buildShells(VkCommandBuffer command);
    void clearShells();
    // After the tables: publishes scene::shell::status.
    void publishShells();
    std::vector<MeshConversion> conversions; // reused storage; see Gpu::prepare
    std::unique_ptr<WorkerPool> workers;
    struct Tlas {
      std::shared_ptr<Accel> accel;
      std::unique_ptr<Buffer> instances;
      trace::TlasPolicy policy;
      // Software: the top level's tree, kept for refits.
      std::unique_ptr<trace::software::TopBuilder> softwareBuilder;
      // Combined TLAS only: the combinedStaticStamp whose static instances
      // this slot's instance buffer already holds (0: none).
      uint64_t prefix = 0;
    } tlas[3]; // static, dynamic, combined (rtx.native.pathtrace.combinedTlas)
    // Combined TLAS: its policy and the static part's instance records, kept
    // while the static inputs do not change.
    trace::CombinedTlasPolicy combinedPolicy;
    std::vector<VkAccelerationStructureInstanceKHR> combinedStatic, combinedDynamic;
    // The frame's sun and sky (PathTracer::overlayLighting).
    OverlayLighting overlay;
    uint64_t combinedStaticStamp = 0;
    bool combinedStaticValid = false;
    void buildCombinedTop(VkCommandBuffer command, const std::vector<trace::InstanceInput> &staticInputs,
                          const std::vector<trace::InstanceInput> &dynamicInputs, bool force,
                          uint64_t staticGeneration);
    struct ContentHash {
      size_t operator()(const std::string &content) const {
        return size_t(scene::fastHash(content.data(), content.size()));
      }
    };
    std::unordered_map<std::string, std::weak_ptr<Geometry>, ContentHash> geometryCache;
    // Persistent static set ("rtx.native.scene.persistentStatic"): the units
    // (with their temporal history) and the frame tables that keep their
    // surface table entries across frames. The Env of the tables: the
    // tracer's mesh views.
    struct TableViews {
      using View = MeshView;
      using VertexTable = scene::TemporalTable<std::shared_ptr<trace::detail::Buffer>>;
      using Span = scene::TraceFrame::InstanceList::ConstSpan;
      PathTracer::Gpu *gpu = nullptr;
      VkCommandBuffer command = VK_NULL_HANDLE;
      void resolveViews(const std::vector<Span> &instances, std::vector<const MeshView *> &views);
      bool findViews(const std::vector<Span> &instances, std::vector<const MeshView *> &views);
      std::shared_ptr<const void> owner(const MeshView &view, uint32_t surface) const {
        return view.vertices.at(surface);
      }
      // TraceSurface::shell (frame_tables.h shellFields): eligible once
      // requestShells sized the geometry's shells; the address once built.
      static uint64_t shellAddress(const MeshView &view, uint32_t surface, bool &eligible) {
        const auto &shells = view.geometry->shells;
        eligible = surface < shells.size();
        return eligible && shells[surface] ? shells[surface]->address : 0;
      }
      [[noreturn]] void tooManyObjects(std::source_location where = std::source_location::current()) const {
        platform::raise(VK_ERROR_TOO_MANY_OBJECTS, where);
      }
    };
    scene::StaticScene statics;
    trace::FrameTables<TableViews> tables;
    std::vector<std::shared_ptr<const void>> retiredStates;
    uint64_t prepareSerial = 0, renderedSerial = 0;
    // The frame tables' prefix version this slot's surface table holds.
    uint64_t tableVersion = 0;
    // The static prefix's texture descriptors, resolved once per prefix.
    std::vector<VkDescriptorImageInfo> prefixTextures;
    std::vector<uint32_t> prefixSrgbSlots; // prefixTextures' sRGB-encoded slots
    uint64_t prefixTexturesGeneration = 0;
    bool staticValidation = false, staticMismatchLogged = false;
    PathTracer::StaticStatistics staticStatistics;
    scene::OpacityCache opacityCache;
    scene::SurfaceEmissionCache surfaceEmissionCache;
    using MeshViewKey = std::tuple<const scene::Mesh *, uint64_t, uint32_t, std::string>;
    struct MeshViewKeyHash {
      size_t operator()(const MeshViewKey &key) const {
        const auto &opaque = std::get<3>(key);
        const uint64_t values[] = {uint64_t(reinterpret_cast<uintptr_t>(std::get<0>(key))), std::get<1>(key),
                                   std::get<2>(key), scene::fastHash(opaque.data(), opaque.size())};
        return size_t(scene::fastHash(values, sizeof(values)));
      }
    };
    // Looked up once per traced instance per frame; iteration order is unused
    // beyond collecting BLAS builds, whose results do not depend on order.
    std::unordered_map<MeshViewKey, MeshView, MeshViewKeyHash> meshes;
    // Update lineage -> its current view. Keyed like MeshViewKey with the
    // stream in place of the mesh: skinned lineages keep one view per instance.
    using UpdateViewKey = std::tuple<const scene::MeshUpdateStream *, uint64_t, uint32_t, std::string>;
    std::map<UpdateViewKey, MeshViewKey> updateViews;
    // Views of per-instance skins (keys with an instance), which retire when
    // unused; rigid views retire only when their CPU mesh is released, so
    // retirement scans them only after scene::meshReleases changed.
    std::unordered_set<const MeshViewKey *> deformViews;
    uint64_t meshReleasesSeen = ~0ull;
    std::vector<std::shared_ptr<Geometry>> retiredGeometry;
    std::vector<std::shared_ptr<Buffer>> retiredBuffers;
    std::vector<std::shared_ptr<Geometry>> compactPending;
    remixapi_TracingStatisticsEXT stats = {.structSize = sizeof(remixapi_TracingStatisticsEXT)};
    struct Sharc {
      std::unique_ptr<Buffer> hash, accumulation, resolved, counters, readback;
      VkPipeline update{}, resolve{};
      VkQueryPool timestamps{};
      bool clear = true, pending = false, hasReceivers = false;
      scene::TemporalEpoch epoch{};
      uint64_t reset = 0, warmFrames = 0;
      uint32_t scale = 0, bounces = 0, responsiveFrames = 0, warmTarget = 64;
      // Frames left of the window dynamic geometry shortens, and this frame's
      // update grid (sharcDownscale, coarser above sharcMaxUpdatePaths).
      uint32_t motionFrames = 0, downscale = 1;
      uint32_t localConfig[4] = {};
      float localIntensity = 0, localRange = 0;
      float previousEye[3] = {}, light[9] = {};
      std::vector<uint8_t> geometry, dynamicGeometry;
      uint64_t geometryGeneration = 0; // the frame tables' static prefix geometry holds
      remixapi_SharcStatisticsEXT stats{.structSize = sizeof(remixapi_SharcStatisticsEXT)};
    } sharc;
    struct LinearCapture {
      std::unique_ptr<Buffer> readback;
      std::string path;
      VkExtent2D extent{};
      bool packedPbr = false, hitDistance = false;
    } linearCapture;
    void captureLinear(VkCommandBuffer command);
    void completeLinearCapture();
    struct FrameResources {
      std::string traceState;
      LinearCapture linearCapture;
      VkDescriptorSet set = VK_NULL_HANDLE;
      VkQueryPool timestamps = VK_NULL_HANDLE, compaction = VK_NULL_HANDLE, sharcTimestamps = VK_NULL_HANDLE;
      uint32_t compactionCapacity = 0;
      bool timingPending = false, sharcPending = false, guidingPending = false, reusePending = false,
           rayPending = false;
      std::unique_ptr<Buffer> bloodReports;
      std::vector<uint64_t> bloodReported;
      std::unique_ptr<Buffer> table, uniform, scratch, topScratch, sheetMaterials, instances[3], woundVertices,
          flowCells;
      std::array<std::shared_ptr<const scene::FlowVolume>, 3> flowVolumes;
      uint64_t flowCellsVersion = ~0ull;
      uint64_t combinedPrefix = 0; // Tlas::prefix of the combined TLAS's instances
      std::unique_ptr<Buffer> tableUpload;
      std::vector<uint8_t> tableShadow;
      std::unique_ptr<Buffer> lightNodes, lightEmitters, torchNodes, torchEmitters, emissiveNodes, emissiveEmitters;
      std::unique_ptr<Buffer> sharcReadback, guidingReadback, reuseReadback, rayReadback;
      uint64_t lightGeneration = 0, torchGeneration = 0, emissiveGeneration = 0;
      uint64_t lightInstance = 0, torchInstance = 0, emissiveInstance = 0;
      std::vector<std::unique_ptr<Buffer>> uploads;
      Staging staging;
      PrimaryRecording primaryRecording;
      std::vector<std::shared_ptr<Accel>> retired;
      std::vector<std::shared_ptr<Geometry>> compactPending, retiredGeometry;
      std::vector<std::shared_ptr<Buffer>> retiredBuffers;
      scene::TemporalTable<std::shared_ptr<Buffer>> retiredVertices;
      std::vector<std::shared_ptr<const void>> retiredStates;
      uint64_t tableVersion = 0;
    } frames[gpuFrameCount];
    uint32_t frameIndex = 0;
    void swapFrame(FrameResources &frame);
    void selectFrame(uint32_t slot);
    void beginSharc(const TraceOptions &options);
    void destroySharc(bool temporalOnly = false);
    // geometryGeneration: nonzero when geometry is the frame tables' static
    // prefix of that generation (equal generations, equal bytes).
    void configureSharc(Frame &frame, const TraceOptions &options, scene::TemporalEpoch epoch,
                        const std::vector<uint8_t> &geometry, uint64_t geometryGeneration,
                        const std::vector<uint8_t> &dynamicGeometry, bool hasReceivers);
    void recordSharc(VkCommandBuffer command);
    void finishSharc(VkCommandBuffer command);
    // Delta uploads (commitMesh): shading vertices assembled on the GPU from new
    // positions and normals (0: the previous version's, unchanged) and the
    // previous version's texture coordinates and colors. Jobs run after this frame's copies, before the BLAS builds.
    struct AssembleJob {
      VkDeviceAddress positions = 0, normals = 0, previous = 0, target = 0;
      uint32_t count = 0, reserved = 0;
    };
    static_assert(sizeof(AssembleJob) == 40);
    VkPipelineLayout assembleLayout = VK_NULL_HANDLE;
    VkPipeline assemble = VK_NULL_HANDLE;
    bool assembleFailed = false; // Creation failed: always upload in full.
    std::vector<AssembleJob> assembleJobs;
    void createAssemblePipeline();
    void recordAssemble(VkCommandBuffer command);
    // GPU skinning (vertex-skin.comp): a skinned view's new BLAS positions and
    // shading vertices from its uploaded bind pose and this frame's bones.
    struct SkinJob {
      VkDeviceAddress source = 0, weights = 0, indices = 0, bones = 0, positions = 0, target = 0;
      uint32_t count = 0, bonesPerVertex = 0;
      VkDeviceAddress water = 0; // the water its mesh lies on (waterMeshField); + 1: its spray's
    };
    static_assert(sizeof(SkinJob) == 64);
    VkPipelineLayout skinLayout = VK_NULL_HANDLE;
    VkPipeline skin = VK_NULL_HANDLE;
    bool skinFailed = false; // Creation failed: skinned views convert on the CPU.
    std::vector<SkinJob> skinJobs;
    void createSkinPipeline();
    // A skinned view's frame on the GPU (MeshConversion::gpuSkin).
    void commitSkin(VkCommandBuffer command, MeshConversion &conversion);
    // After a CPU conversion of a skinned view: its bind pose for commitSkin.
    void uploadSkinSource(VkCommandBuffer command, MeshConversion &conversion);
    // remixapi_InstanceInfoWoundCutEXT (vertex-wound.comp): each wounded
    // surface's vertices evaluated at their bind pose into this frame slot's
    // woundVertices, from its wound record in the surface table.
    struct WoundJob {
      VkDeviceAddress record = 0, target = 0;
      uint32_t count = 0, unused = 0;
    };
    static_assert(sizeof(WoundJob) == 24);
    VkPipelineLayout woundLayout = VK_NULL_HANDLE;
    VkPipeline wound = VK_NULL_HANDLE;
    bool woundFailed = false;
    std::unique_ptr<Buffer> woundVertices;
    void createWoundPipeline();
    // After the surface table's upload: the frame's wound vertices (their
    // address, 0 without wound records); a barrier makes them readable.
    VkDeviceAddress evaluateWounds(VkCommandBuffer command);
    // A lighting pipeline compiled with guidance off (its variants are lazy).
    struct LightingRequest {
      trace::Stage stage;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      VkPipeline *out = nullptr;
      bool supportsGuiding = true, supportsRoulette = true;
      bool splitDirect = false;
      bool variants = true;              // selected through selectLightingPipeline: prewarm its variants
      bool separateIndirect = false;     // an opaque pass built as the separate indirect pass's consumer
      bool background = false;           // compiled off the awaited batch; requested again when needed
      bool supportsSplit = false;        // stage uses enableSplitLighting (opaque / splitDirect)
      bool supportsSplitPrimary = false; // stage uses primaryRole=1/2 when splitPrimary is enabled
      uint32_t queues = 0;               // variantLocalQueue | variantPeelQueue: a wavefront shade kernel's
    };
    // Decompresses and compiles the requests whose pipeline does not exist yet
    // as one batch, concurrently on the compiler workers, and registers each as a lighting
    // pipeline. Throws a failure after every request has completed. While
    // deferLighting is set (configuration preparation) it only schedules the
    // batch; finishLightingPipelines() then awaits every scheduled batch, so
    // separate passes' pipelines compile together. No pass reads its pipeline
    // handles before recording.
    void createLightingPipelines(const std::vector<LightingRequest> &requests);
    // createLightingPipelines that waits (up to two minutes) for pipelines
    // another worker is still compiling, for passes a frame cannot go without.
    void awaitLightingPipelines(const std::vector<LightingRequest> &requests);
    void finishLightingPipelines();
    bool deferLighting = false;
    // A configuration's temporal lighting pipelines, by role.
    struct TemporalTargets {
      VkPipeline *indirect, *opaque, *transparency, *frontGuides, *psr, *psrShade, *single, *sheet, *splitDirect,
          *restirInitial, *restirSpatial, *confidence;
    };
    std::vector<LightingRequest> temporalRequests(bool split, bool sigma, bool local, bool restirPasses, bool reblur,
                                                  bool separateIndirect, const TemporalTargets &targets) const;
    // The wavefront indirect kernels' requests (configureWavefront).
    std::vector<LightingRequest> wavefrontRequests(uint32_t queues);
    // Queues the other configurations' temporal pipelines for idle compiler
    // workers (rtx.native.pathtrace.precompileConfigurations).
    void prewarmTemporalConfigurations(bool separateIndirect);
    bool prewarmingLighting = false; // createLightingPipelines only queues, in the background
    std::vector<LightingRequest> deferredLighting;
    trace::SceneSignature lastScene;
    uint64_t sequence = 0;
    float previousDirectClamp = 0, previousIndirectClamp = 0;
    bool previousFireflyFilter = false, previousRelativeClamps = false;
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();

    bool preparing = false, preparedRasterPrimary = true;
    bool preparedPerspective = false, preparedLocal = false, preparedEmissive = false;
    void createRawPipelines();
    void configureFrame(const TraceOptions &options, bool perspective, bool local);
    ~Gpu();
    std::shared_ptr<trace::detail::BufferCache> bufferCache = std::make_shared<trace::detail::BufferCache>();
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags);
    std::unique_ptr<Buffer> buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host = false,
                                   bool reusable = false);
    void write(Buffer &buffer, const void *data, size_t size);
    // Writes consecutive parts; offset skips bytes the buffer already holds.
    void write(Buffer &buffer, std::initializer_list<std::pair<const void *, size_t>> parts, size_t offset = 0);
    void hostBuffer(std::unique_ptr<Buffer> &out, const void *data, size_t size, VkBufferUsageFlags usage);
    std::unique_ptr<Buffer> upload(VkCommandBuffer command, const void *data, size_t size, VkBufferUsageFlags usage);
    std::shared_ptr<Accel> acceleration(VkDeviceSize size, VkAccelerationStructureTypeKHR type);
    VkBuildAccelerationStructureFlagsKHR flags(bool deform) const;
    MeshView &mesh(VkCommandBuffer command, const scene::Draw &draw,
                   const std::vector<const scene::OpacityPartition *> &partitions);
    uint64_t geometryTicks = 0; // FramePerformanceEXT geometry time, per-instance timer.
    void complete(VkCommandBuffer command);
    void buildBottom(VkCommandBuffer command);
    void profileAcceleration(); // REMIX_ACCEL_PROFILE (rendering.cpp)
    // Records the builds of these BLASes' unbuilt micromaps, before the BLAS builds.
    void buildMicromaps(VkCommandBuffer command, const std::vector<std::shared_ptr<Geometry>> &work);
    std::unique_ptr<Buffer> topScratch;
    // staticGeneration: nonzero when staticInputs are the frame tables' static
    // prefix of that generation; one the static TLAS was built from (or found
    // equal to) is not compared again.
    // faceCulling: rtx.native.pathtrace.hardwareFaceCulling (trace::instanceFlags).
    // combined: rtx.native.pathtrace.combinedTlas; builds only tlas[2].
    void buildTop(VkCommandBuffer command, const std::vector<trace::InstanceInput> &staticInputs,
                  const std::vector<trace::InstanceInput> &dynamicInputs, bool force, uint64_t staticGeneration,
                  bool faceCulling, bool combined);
    uint64_t tlasStaticGeneration = 0;
    bool topFaceCulling = false; // the setting the TLAS instance flags were built with
    bool topCombined = false;    // the TLAS layout last built
    std::unique_ptr<Image> image(bool colorAttachment = false, VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT,
                                 VkExtent2D size = {});
    void destroyPost();
    void beginFrame(const TraceOptions &options);
    void destroyTarget();
    void prepare(VkCommandBuffer command, RasterRenderer &resources, const TraceOptions &options,
                 scene::TraceFrame &scene);
  };
} // namespace remix
