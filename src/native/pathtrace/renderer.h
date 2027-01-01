#pragma once
#include "pathtrace/path_inspection.h"
#include "denoise/renderer.h"
#include "pathtrace/options.h"
#include "runtime/settings.h"
#include "runtime/sky_control.h"
#include "postfx/motion_blur.h"
#include "postfx/renderer.h"
#include "raster/renderer.h"
#include "scene/display.h"
#include "scene/trace_frame.h"
#include "scene/up_axis.h"
#include "upscale/neural_uplift.h"
#include <remix/remix_native_ext.h>
#include "pathtrace/block_costs.h"
#include <array>
#include <functional>
#include <vector>
#include <vulkan/vulkan.h>

namespace remix::trace {
  // The surface table step of the slowest frame since this was last read
  // (diagnostics): its size, and what growing its buffers, writing it and
  // finding the changed blocks took.
  struct TableCosts {
    double total = 0, grow = 0, write = 0, compare = 0;
    uint64_t bytes = 0, capacity = 0, grown = 0, copied = 0;
  };
  inline TableCosts g_tableCosts;

  // New blocks of buffer memory since this was last read (diagnostics): how
  // each was come by, and the slowest. `ready`: a spare allocated ahead was
  // there; `awaited`: one was still being allocated; `none`: no spare of that
  // memory type (its first block); `large`: a buffer over the block size.
  struct BlockCosts {
    uint32_t ready = 0, awaited = 0, none = 0, large = 0;
    double slowest = 0;
    uint64_t slowestBuffer = 0;
    uint32_t slowestType = 0, slowestHow = 0, slowestBlocks = 0;
    bool slowestHost = false;
    // The slowest binding of a buffer to its memory and mapping of a block.
    double slowestBind = 0, slowestMap = 0, slowestCreate = 0;
    bool bindFirst = false; // that binding was the first into its block
  };
  inline BlockCosts g_blockCosts;

  // The acceleration structure step of the slowest frame since this was last
  // read (diagnostics), by what it called. `now` is the frame being recorded.
  struct AccelCosts {
    double total = 0, bottom = 0, top = 0, create = 0, record = 0, queryPool = 0, instances = 0, sizes = 0;
    // The combined top level: its policy's decision, the instance records,
    // their write, the structure and scratch buffers, the build command.
    double decide = 0, fill = 0, write = 0, storage = 0, topRecord = 0, storageInstances = 0, storageAccel = 0;
    uint64_t written = 0;
    uint32_t created = 0, bottomBuilds = 0, topInstances = 0, staticFilled = 0;
    // Of bottomBuilds: refits, and the triangles built and refitted.
    uint32_t bottomRefits = 0;
    uint64_t builtTriangles = 0, refitTriangles = 0;
    bool update = false, staticChanged = false, keptPrefix = false;
  };
  inline AccelCosts g_accelNow, g_accelCosts;

  // The CPU scene preparation (PathTracer::prepareScene) since this was last
  // read (diagnostics), summed and of its slowest frame, by step: the frame's
  // instances and emitters, the opacity cache prune, staging the lighting
  // state, gathering the lights, the per-family trees, the combined tree's
  // update and the light visibility table.
  struct SceneCosts {
    double total = 0, frame = 0, prune = 0, stage = 0, gather = 0, split = 0, tree = 0, visibility = 0;
  };
  struct SceneCostTotals {
    SceneCosts sum, slowest;
    uint64_t frames = 0;
    uint32_t lights = 0; // the combined tree's input in the slowest frame
  };
  inline SceneCostTotals g_sceneCosts;

  // Light hierarchy uploads since this was last read (diagnostics): whole
  // copies, copies of only the changes, bytes and copy regions.
  struct LightUploads {
    uint64_t whole = 0, partial = 0, bytes = 0, regions = 0;
  };
  inline LightUploads g_lightUploads;
} // namespace remix::trace

namespace remix {
  class PathTracer {
  public:
    // Records the paths of render pixel (x, y) each frame; x < 0 stops.
    void inspectPixel(int x, int y);
    PathInspection pathInspection() const;
    static constexpr uint32_t textureLimit = 4096;
    PathTracer();
    ~PathTracer();
    // opacityMicromaps: VK_EXT_opacity_micromap and synchronization2 are
    // enabled on the device. softwareRayQuery: the device has no ray
    // queries; acceleration structures are built on the CPU and traversed by
    // the shaders (pathtrace/software_bvh.h).
    void initialize(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily, bool preparing = false,
                    bool rasterPrimary = true, std::shared_ptr<postfx::State> exposureState = {},
                    bool opacityMicromaps = false, bool softwareRayQuery = false);
    std::shared_ptr<postfx::State> exposureState() const;
    // The world's up axis as detected so far (volumetricUpAxis Auto). A tracer
    // that replaces another starts from its detection: starting over, it would
    // change axis some frames in, which is a changed scene and restarts
    // accumulation.
    scene::UpAxisDetector upAxis() const;
    void setUpAxis(const scene::UpAxisDetector &detector);
    VkExtent2D renderExtent() const;
    void setPostProcessing(postfx::Renderer *renderer, bool retainExposure = false);
    // The display target is UNORM (SDR) or float (HDR10): the composite writes
    // gamma 2.2 values.
    void configureTarget(VkRenderPass pass, VkExtent2D extent, VkFormat depthFormat, VkImageView depthView);
    // What the display is sent (scene/display.h). Applies from the next record().
    using DisplayOutput = scene::DisplayOutput;
    void setDisplayOutput(const DisplayOutput &output);
    VkRenderPass skyPass() const;
    // The view depth of the frame being traced (the denoiser's guide, R32
    // float, GENERAL layout, render resolution): what host passes sample as
    // REMIXAPI_HOST_TARGET_VIEW_DEPTH_EXT. None without a denoiser.
    VkImageView viewDepth() const;
    // The same of the frame's first surfaces that are not sheets, and the
    // transmittance of the sheets in front of them before fog (RGBA16 float):
    // REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT and _VIEW_TRANSMITTANCE_EXT.
    VkImageView viewOpaqueDepth() const;
    VkImageView viewTransmittance() const;
    // Paint on the next prepared frame's surfaces
    // (REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT): an image of renderExtent()
    // (GENERAL layout) whose rgb multiplies each pixel's first surface that is
    // not a sheet, under the sheets and media composed over it. `draw` fills
    // it, recorded once the opaque pass has left that surface's view depth (R32
    // float, GENERAL layout), given the camera's jitter in pixels; false: no
    // paint this frame. A null view: none. Taken by that prepare; ignored
    // without a denoiser or upscaler.
    struct SurfacePaint {
      VkImageView view = VK_NULL_HANDLE;
      std::function<bool(VkCommandBuffer, VkImageView opaqueDepth, const float jitter[2])> draw;
    };
    void setSurfacePaint(SurfacePaint paint);
    // Called by the next prepared frame once its opaque surfaces are lit, to
    // add to their reflections: images in GENERAL, with storage and sampled
    // usage. Taken by that prepare; not called without any temporal pass
    // (raw frames, accumulation). Returns whether it recorded its pass.
    struct ReflectionInputs {
      VkExtent2D extent{};
      // For Ray Reconstruction (`reconstruction`), whose input this is: `target`
      // is the frame's light, to add to; diffuse and specular albedo; normal
      // and roughness; the distance a reflection travelled, to update.
      // Else the surfaces' light is denoised already, and `target` takes what
      // lies before each reflection: its light, times the surface's
      // reflectance, and in w how much of the reflection it lets through.
      // It holds the specular albedo and the reflection's distance; `normal`
      // is NRD's packing; with hitDistanceScale (REBLUR's A, world units; 0:
      // no REBLUR) `specular` holds the denoised reflection, its distance in w.
      bool reconstruction = false;
      float hitDistanceScale = 0;
      VkImageView target, diffuse, specular, normal, hitDistance;
      // View depth; mirrors (inputs.glsl loadMirror), this frame's when `mirrored`.
      VkImageView depth, mirrors;
      bool mirrored = false;
      scene::Matrix inverseCameraRelative{}, view{};
      float eye[3] = {}, jitter[2] = {};
    };
    using Reflections = std::function<bool(VkCommandBuffer, const ReflectionInputs &)>;
    void setReflections(Reflections draw);
    // Keeps the volumetric cells lit for what is drawn over the frame and reads
    // overlayLighting()'s, each cell once in `interval` frames when no medium
    // needs them (0: only as LIT sprites ask, every 16). `wanted`: at that rate
    // only the cells asked for (OverlayLighting::volumeStamps), the others
    // seldom.
    void setOverlayCells(uint32_t interval, bool wanted = false);
    // What lit the frame last prepared, for effects drawn over it (particles):
    // the sun (propagation direction, radiance), the sky (radiance; w above
    // zero with an environment, which `environment` samples through
    // domeTransform, scaled by the radiance), the clouds' shadow on the sun
    // (sky::Renderer::cloudShadow; a null view without one), the up axis in
    // effect and the scene's TLAS.
    struct OverlayLighting {
      float sunDirection[3] = {0, 0, -1};
      float sunRadiance[3] = {}; // irradiance, as surfaces take it
      float sunMedium = 1;       // times it: what the volumetric cells take (irradiance / pi)
      float skyRadiance[4] = {};
      VkDescriptorImageInfo environment{};
      bool environmentSrgb = false; // its texels are sRGB-encoded: decoded with pow 2.2
      float domeTransform[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
      VkDescriptorImageInfo cloudShadow{};
      float cloudShadowTransform[3][4] = {};
      uint32_t cloudShadowSlices = 0;
      uint32_t upAxis = 2;
      VkAccelerationStructureKHR scene = VK_NULL_HANDLE;
      // The volumetric cells (volume.glsl), for LIT sprite overlays: the
      // buffer (null: none this frame), the grids' eye, a first-level cell
      // in world units, cells a side and levels.
      VkBuffer volumeCells = VK_NULL_HANDLE;
      float volumeEye[3] = {};
      float volumeCellUnits = 0;
      uint32_t volumeCellsPerSide = 0, volumeLevels = 0;
      // Who reads a cell asks for the next frames' light there by storing
      // volumeStamp at uint volumeStamps + the cell's index (0: not kept).
      uint32_t volumeStamps = 0, volumeStamp = 0;
    };
    OverlayLighting overlayLighting() const;
    upscale::Statistics upscalingStatistics() const;
    upscale::NeuralUpliftStatistics neuralUpliftStatistics() const;
    // What frame generation needs of the frame just prepared: the upscaler's
    // depth and motion and the cameras of this and the previous frame
    // (unjittered). Not valid without an upscaler.
    struct FrameGenerationInputs {
      upscale::FrameGenerationInputs images;
      scene::Matrix view{}, projection{}, previousView{}, previousProjection{};
      float frameMilliseconds = 0; // since the previous frame, as the upscaler was given
      bool reset = true;           // no usable previous frame
      bool valid = false;
    };
    FrameGenerationInputs frameGeneration() const;
    void setNgx(std::shared_ptr<upscale::Ngx> ngx);
    void prepareConfiguration(const TraceOptions &options, bool perspective, bool local, bool emissive,
                              uint32_t failedBackends = 0, const std::string &failure = {});
    bool finishPreparation(VkQueue queue);
    // Submits the setup of reconstruction recreated in place (a Ray
    // Reconstruction model or preset change in beginFrame) ahead of the frame.
    void finishReconstruction(VkQueue queue);
    void beginFrame(const TraceOptions &options, const RasterRenderer &resources);
    void selectFrame(uint32_t slot);
    void submitted();
    remixapi_ShadowStatisticsEXT shadowStatistics() const;
    remixapi_LocalLightStatisticsEXT localLightStatistics() const;
    remixapi_LocalLightGuidingStatisticsEXT localLightGuidingStatistics() const;
    remixapi_LocalLightSetStatisticsEXT localLightSetStatistics() const;
    remixapi_CameraCullingStatisticsEXT cameraCullingStatistics() const;
    remixapi_DenoisingStatisticsEXT denoisingStatistics() const;
    bool translucencyDenoiserActive() const;
    remixapi_SharcStatisticsEXT sharcStatistics() const;
    void destroyTarget();
    // Traces the resources' persistent static set (staticDrawn) from the
    // tracer's own copy of it; may expand the set into the draw list when a
    // frame cannot (NativeResources::expandStatic).
    scene::TraceFrame prepareScene(RasterRenderer &resources, const TraceOptions &options) const;
    // Gives a prepared frame's lighting state back to the tracer when the
    // frame is not traced (prepare takes it otherwise); a no-op after prepare.
    void returnScene(scene::TraceFrame &frame) const;
    void prepare(VkCommandBuffer command, RasterRenderer &resources, const TraceOptions &options,
                 scene::TraceFrame &scene);
    void record(VkCommandBuffer command);
    // OpenXR eye visibility (runtime/xr_resolve.h, pathtrace/xr_eyes.cpp):
    // before prepare, the eyes' cameras for that frame; after it, where the
    // eye pass left its pixels (no addresses: it did not run).
    struct XrEyes {
      bool active = false;
      uint32_t width = 0, height = 0; // per eye
      float worldFromClip[2][16]{};   // inverse eye cameras (Vulkan Y), column-major
      float position[2][3]{};
    };
    struct XrEyeTrace {
      VkDeviceAddress eyes[2] = {0, 0}; // width * height uvec4 each (pathtrace.comp XR_EYE_PASS)
      VkDeviceAddress calibration = 0;  // two slots of {int, uint} (xr_eye.frag)
      uint32_t stride = 0, slot = 0;    // texels per row; the slot cleared for this frame
    };
    void setXrEyes(const XrEyes &eyes);
    XrEyeTrace xrEyeTrace() const;
    remixapi_TracingStatisticsEXT statistics() const;
    bool adaptiveTerminationAvailable() const;
    void resetPerformance();
    remixapi_FramePerformanceEXT performance() const;
    // Phases of prepare/record for FrameBreakdownEXT; reset with resetPerformance.
    remixapi_FrameBreakdownEXT breakdown() const;
    // REMIX_FRAME_DIGEST diagnostics: an address-free hash of the last
    // prepared frame's GPU inputs (surface table, instances, primary draws).
    uint64_t frameDigest() const;
    // The persistent static set in the last prepared frame (Diagnostics).
    struct StaticStatistics {
      bool active = false;              // traced from the kept static set
      uint64_t units = 0, surfaces = 0; // its traced instances and table entries
      uint64_t reusedSurfaces = 0;      // static entries taken from kept tables
      uint64_t rebuiltSurfaces = 0;     // static entries of units built this frame
      uint64_t dynamicSurfaces = 0;     // entries of the frame's other instances
      uint64_t rebuiltUnits = 0, changes = 0, temporalSurfaces = 0, relayouts = 0;
      double syncMilliseconds = 0;              // within scene preparation
      double tableMilliseconds = 0;             // within trace surfaces
      uint64_t validations = 0, mismatches = 0; // "persistentStaticValidation"
      char mismatch[128] = {};                  // the first mismatch found
    };
    StaticStatistics staticStatistics() const;
    // Rebuilds the kept static tables from scratch every frame and compares.
    void setStaticValidation(bool enabled);
    // The NUMOS sky: the profile's sky settings, the game's control over
    // them (remix_sky_ext.h), and why the device cannot run it (empty when
    // it can). Applies from the next prepared frame.
    void setSky(const config::SkySettings &settings, const config::SkyControl &control, const std::string &unavailable);
    struct SkyStatus {
      bool supported = false, active = false;
      std::string reason; // why the sky is not active, or empty
    };
    SkyStatus skyStatus() const;
    // What the sky did in the last recorded frame; any thread.
    config::SkyState skyState() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix
