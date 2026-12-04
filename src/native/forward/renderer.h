#pragma once
#include "forward/bake/content.h"
#include "forward/options.h"
#include "scene/display.h"
#include "forward/probes/data.h"
#include "forward/ray/reflections.h"
#include "forward/shadows/plan.h"
#include "raster/renderer.h"
#include "postfx/renderer.h"
#include <memory>
#include <remix/remix_bake_ext.h>
namespace remix::pipeline {
  class Service;
}

namespace remix::forward {
  namespace probes { class Authoring; class StandaloneCapture; }
  namespace bake {
    class Controller;
  }
  struct Statistics {
    struct CpuRecording {
      struct Preparation {
        double selection = 0, draws = 0, lighting = 0;
        double uploads = 0, materials = 0, publication = 0;
        double drawUploadMilliseconds = 0;
        uint64_t drawUploadBytes = 0;
        uint32_t drawUploadRanges = 0;
        uint32_t retainedDrawsReused = 0, retainedDrawsPrepared = 0;
      } preparation;
      struct OpaqueVisibility {
        double seedMilliseconds = 0;
        uint64_t boundsBytes = 0, indirectBytes = 0;
        uint32_t gpuCommands = 0;
      } opaqueVisibility;
      double bake = 0, liveScene = 0, frame = 0, world = 0;
      double reflections = 0, waterExposure = 0, publication = 0;
    } cpuRecording;
    struct MaterialBindings {
      uint32_t unique = 0, allocations = 0, writes = 0, reused = 0;
    } materialBindings;
    uint32_t samples = 1, lights = 0, draws = 0, clusters = 0;
    uint32_t debugView = 0; // Active submitted renderer, not a pending settings request.
    bool bicubicLightmaps = false;
    uint32_t activeStyledGroups = 0; // ready, nonzero envelope scales; separate from selected highlights
    bool composedStyledLighting = false;
    uint64_t styledCompositionChunks = 0;
    uint64_t styledCompositionBytes = 0; // derived outputs, including retired frame owners
    // Recorded geometry API calls, after visibility checks and receiver-run
    // splitting. Excludes fullscreen/post-processing, raster overlays and UI.
    struct DrawCalls {
      uint32_t worldDepth = 0, worldColor = 0, terrain = 0, water = 0;
      uint32_t staticSunShadow = 0, movingSunShadow = 0;
      uint32_t staticLocalShadow = 0, movingLocalShadow = 0;
      uint32_t viewModelColor = 0;
      uint32_t viewModelSunShadow = 0, viewModelLocalShadow = 0;
      uint32_t capturedDepth = 0, unconditionalCapturedDepth = 0;
      uint32_t worldDepthLogical = 0, batchedDepthSources = 0;
      uint32_t residentColorRanges = 0, residentColorCalls = 0, residentMappedRanges = 0;
    } drawCalls;
    uint32_t shadowedLights = 0, shadowOverflow = 0, staticShadowUpdates = 0;
    uint32_t movingLocalUpdates = 0, movingLocalReuses = 0;
    uint32_t staticSunUpdates = 0, movingSunUpdates = 0, capturedCasters = 0, liveCasters = 0;
    std::array<uint32_t, cascadeCount> movingSunDraws{}; // submitted draws per world cascade
    uint32_t staticCasterPreparations = 0, emptyMovingShadowMaps = 0;
    struct LocalShadowDraws {
      uint64_t lightId = 0;
      bool active = false;
      std::array<uint32_t, shadows::faces> frozen{}, moving{};
    };
    // Submitted draw calls per cubemap face, not distinct objects or GPU samples.
    std::array<LocalShadowDraws, shadows::maximumLights> localShadowDraws{};
    uint32_t clusterLightCapacity = clusterCapacity;
    uint32_t clusteredLights = 0, fullyBakedLights = 0;
    uint32_t clusterBuildLights = 0; // Broad-phase candidates, including any fallback tail.
    uint32_t analyticLights = 0, aggregateLights = 0, selectedAggregateLights = 0;
    // Positive selected-aggregate response weights; the roles can overlap.
    uint32_t selectedHighlightLights = 0, selectedMixedShadowLights = 0;
    uint32_t requiredMixedLights = 0; // Clustered subset whose host requests a mixed response.
    struct ProbeVisibility {
      uint32_t lights = 0, groups = 0;
      uint64_t fieldBytes = 0, residentBytes = 0, peakResidentBytes = 0;
      uint64_t selectionHash = 0, recordedGathers = 0, completedReuses = 0;
    } probeVisibility;
    uint64_t targetBytes = 0, geometryBytes = 0, bufferBytes = 0;
    uint64_t rigidUploadCreates = 0, rigidUploadReuses = 0, spareGeometryBytes = 0;
    uint64_t posedUploads = 0, posedUploadReuses = 0;
    uint64_t accelerationBytes = 0;
    bake::ContentHashes bakeContent;
    ray::Statistics rayReflections;
    ray::Statistics rayGI;
    postfx::Statistics postProcessing;
    probes::Header reflectionProbes;
    probes::LayerIdentities reflectionIdentities{};
    uint32_t boundReflectionDraws = 0, unresolvedReflectionDraws = 0;
    probes::AuthoringStatistics authoredReflections;
    struct IrradianceGrid {
      std::array<uint32_t, 3> dimensions{};
      uint32_t slots = 0, usable = 0;
      float spacingMetres = 0;
      float finestSpacingMetres = 0;
      uint32_t coarseRecords = 0;
      std::array<uint32_t, 3> patchCounts{}; // 2x, 4x, 8x; not uniform coverage
    } irradianceGrid;
    float reflectionSceneScale = 1;
    remixapi_BakeStatisticsEXT baking{.structSize = sizeof(remixapi_BakeStatisticsEXT)};
  };
  class Renderer {
  public:
    Renderer();
    ~Renderer();
    // Preparation may run on a worker; activation and retirement require an
    // idle queue. RasterRenderer owns textures, and frames retain draw owners
    // until their fences complete.
    void initialize(VkPhysicalDevice physical, VkDevice device, VkRenderPass output, VkExtent2D extent,
                    Options options, bool encodeOutput, pipeline::Service *pipelines = nullptr,
                    bool hardwareRay = false, std::shared_ptr<bake::Controller> baking = {},
                    uint32_t queueFamily = VK_QUEUE_FAMILY_IGNORED,
                    std::shared_ptr<postfx::State> exposure = {}, bool hardwareSrgb = false,
                    std::shared_ptr<probes::Authoring> authoredReflections = {},
                    std::shared_ptr<probes::StandaloneCapture> standaloneReflections = {},
                    bool multiDrawIndirect = false, bool indirectFirstInstance = false,
                    bool shaderDrawParameters = false);
    // Target replacements may share the map bake. Only the active renderer
    // advances it, on the render thread after the owning frame-slot fence.
    std::shared_ptr<bake::Controller> bakeController() const;
    std::shared_ptr<postfx::State> exposureState() const;
    // Shared across compatible target replacements. Preparation only retains
    // ownership; the active render thread advances captures after slot fences.
    std::shared_ptr<probes::Authoring> reflectionAuthoring() const;
    std::shared_ptr<probes::StandaloneCapture> standaloneCaptures() const;
    // Queue-idle activation retains published bake metadata before the first frame.
    void activate(uint32_t slot);
    void selectFrame(uint32_t slot); // caller has waited for this slot's fence
    // Negative animationSeconds uses the renderer clock. Explicit time supports
    // deterministic rendering tests independently of exposure adaptation.
    void prepare(VkCommandBuffer command, RasterRenderer &resources, float seconds = -1,
                 double animationSeconds = -1);
    void setDisplayOutput(const scene::DisplayOutput &output);
    void composite(VkCommandBuffer command);  // inside the output render pass
    void background(VkCommandBuffer command); // before raster sky and the world composite
    const Statistics &statistics() const;
    const Options &options() const;
    bool owns(const scene::Draw &draw) const;
    void updateLighting(const Options &options); // target-compatible edits, on the render thread
    // XR, each eye rendered on its own: view 1 is a second camera with its own
    // targets and frame state (made on first use). prepare() with view 1
    // selected draws only what is seen from its camera, with view 0's shared
    // work of the same frame (bake, captures, ray scene, shadow maps,
    // exposure): select it after view 0's prepare, and view 0 again after.
    void selectView(uint32_t view);
    uint32_t view() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::forward
