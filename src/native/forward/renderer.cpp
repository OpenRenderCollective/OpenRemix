#include "forward/gpu.h"
#include "forward/bake/storage_options.h"
#include "forward/bake/transport_memory.h"
#include "forward/image_dump.h"
#include "platform/gpu_timers.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace remix::forward {
  void Renderer::Gpu::publishStatistics() {
    statistics.debugView = options.debugView;
    statistics.bicubicLightmaps = options.bicubicLightmaps;
    statistics.composedStyledLighting = bool(frames[slot].styledLighting);
    statistics.styledCompositionChunks = styledLighting ? styledLighting->recordedChunks() : 0;
    statistics.styledCompositionBytes = styledLighting ? styledLighting->bufferBytes() + styledLighting->imageBytes() : 0;
    statistics.baking = baking->statistics();
    const auto &volume = baking->volume();
    statistics.bakeContent = baking->content();
    auto &irradiance = statistics.irradianceGrid;
    irradiance = {};
    if (volume) {
      const auto &header = volume->irradianceHeader;
      std::copy_n(header.dimensions.begin(), 3, irradiance.dimensions.begin());
      irradiance.slots = header.dimensions[3];
      irradiance.usable = volume->usableIrradianceProbes;
      irradiance.spacingMetres = header.originSpacing[3] * volume->sceneScale;
      irradiance.finestSpacingMetres = volume->finestIrradianceSpacing * volume->sceneScale;
      irradiance.coarseRecords = volume->coarseIrradianceProbes;
      irradiance.patchCounts = volume->irradiancePatchCounts;
    }
    // A diffuse publication retains scale precedence over capture metadata.
    statistics.reflectionSceneScale = volume ? volume->sceneScale
        : captureProviders.standaloneSource(techniquePlan.capturePolicy.transport) ? captureProviders.standaloneSceneScale()
                                                         : baking->reflectionSceneScale();
    statistics.authoredReflections = captureProviders.authored()->statistics();
    const auto header = reflectionHeader();
    statistics.reflectionProbes = header ? *header : probes::Header{};
    const auto identities = reflectionIdentities();
    statistics.reflectionIdentities = identities ? *identities : probes::LayerIdentities{};
    bake::TransportMemory transportMemory;
    const auto memory = baking->memory(&transportMemory);
    const auto authoredMemory = captureProviders.authored()->memory(&transportMemory);
    const auto standaloneMemory = captureProviders.standaloneUsed() ? captureProviders.standalone()->memory(&transportMemory)
                                                          : probes::StandaloneCapture::Memory{};
    auto selectedMemory = localSelections.memory();
    if (localSelectionPreparation) {
      const auto prepared = localSelectionPreparation->memory();
      selectedMemory[0] += prepared[0]; selectedMemory[1] += prepared[1];
    }
    statistics.bufferBytes += memory.buffers + authoredMemory.buffers + standaloneMemory.buffers + selectedMemory[0];
    auto &visibility = statistics.probeVisibility;
    visibility = {};
    if (probeVisibility) {
      visibility.residentBytes = probeVisibility->bufferBytes();
      visibility.peakResidentBytes = probeVisibility->peakBufferBytes();
      visibility.recordedGathers = probeVisibility->recordedGathers();
      visibility.completedReuses = probeVisibility->completedReuses();
      statistics.bufferBytes += visibility.residentBytes;
      if (const auto &field = frames[slot].probeVisibility) {
        visibility.lights = uint32_t(field->lights().size());
        visibility.groups = field->groups();
        visibility.fieldBytes = field->bufferBytes();
        // Diagnostic identity of the ordered captured-light slots; never used
        // as a cache key in place of the exact source/ID comparison.
        visibility.selectionHash = 14695981039346656037ull;
        for (uint32_t light : field->lights()) {
          visibility.selectionHash ^= light;
          visibility.selectionHash *= 1099511628211ull;
        }
      }
    }
    statistics.targetBytes = baseTargetBytes + memory.images + authoredMemory.images + standaloneMemory.images + selectedMemory[1] +
                             (waterPass ? waterPass->targetBytes() : 0) +
                             viewModelTarget->bytes() +
                             (viewModelSun ? viewModelSun->bytes() : 0) +
                             (viewModelLocalMaps ? viewModelLocalMaps->memoryBytes() : 0);
    statistics.accelerationBytes = memory.acceleration + authoredMemory.acceleration + standaloneMemory.acceleration;
    if (styledLighting) {
      statistics.bufferBytes += styledLighting->bufferBytes();
      statistics.targetBytes += styledLighting->imageBytes();
    }
    statistics.rayGI = rayLighting.diffuseStatistics();
    statistics.rayReflections = rayLighting.reflectionStatistics();
    const auto rayMemory = rayLighting.memory();
    statistics.bufferBytes += rayMemory.buffers;
    statistics.targetBytes += rayMemory.images;
    statistics.accelerationBytes += rayMemory.acceleration;
  }
  Renderer::Renderer() = default;
  Renderer::~Renderer() = default;
  Renderer::Gpu::~Gpu() {
    destroyOtherView();
    localSelectionPreparation.reset();
    viewModelSun.reset();
    viewModelLocalMaps.reset();
    waterPass.reset();
    captureProviders.releaseAuthoring();
    baking.reset();
    localMaps.reset();
    reflections.reset();
    rayLighting.reset();
    for (auto &frame : frames) {
      if (frame.chartHighlightCopy) vkDestroyEvent(device, frame.chartHighlightCopy, nullptr);
      if (frame.pool)
        vkDestroyDescriptorPool(device, frame.pool, nullptr);
      if (frame.residentMaterialPool)
        vkDestroyDescriptorPool(device, frame.residentMaterialPool, nullptr);
      frame.commands.clear();
      frame.staticCommands.clear();
      frame.terrainCommands.clear();
      frame.waterCommands.clear();
      frame.viewModelCommands.clear();
      frame.viewModelCasters.clear();
    }
    geometries.clear();
    spareGeometry.clear();
    for (auto handle : {opaquePipeline, lightmapPipeline, indexedLightmapPipeline, indexedRoughDielectricPipeline, partialLightmapPipeline, unmappedLightmapPipeline,
                        residentOpaquePipeline, residentLightmapPipeline, residentIndexedPipeline, residentRoughPipeline,
                        depthPipeline, depthLightmapPipeline, depthBatchPipeline, depthBatchIndirectPipeline,
                        shadowPipeline, localShadowPipeline,
                        clusterPipeline, coveredClusterPipeline, compositePipeline, viewModelPipeline, viewModelEarlyPipeline,
                        giViewModelPipeline, giViewModelEarlyPipeline, giOpaquePipeline, giLightmapPipeline,
                        terrainPipeline, terrainLightmapPipeline, terrainPartialLightmapPipeline,
                        giTerrainPipeline, giTerrainLightmapPipeline})
      if (handle)
        pipeline::destroyPipeline(device, handle, nullptr);
    for (auto handle : {layout, compositeLayout, giLayout, coveredClusterLayout})
      if (handle)
        pipeline::destroyPipelineLayout(device, handle, nullptr);
    for (auto handle : {sceneLayout, materialLayout, compositeSetLayout, giSceneLayout, rayShadowLayout, postLayout})
      if (handle)
        pipeline::destroyDescriptorSetLayout(device, handle, nullptr);
    if (worldFramebuffer)
      vkDestroyFramebuffer(device, worldFramebuffer, nullptr);
    sunMaps.reset();
    if (visibilityPool) vkDestroyDescriptorPool(device, visibilityPool, nullptr);
    if (depthBatchIndirectPool) vkDestroyDescriptorPool(device, depthBatchIndirectPool, nullptr);
    if (depthBatchIndirectLayout) pipeline::destroyPipelineLayout(device, depthBatchIndirectLayout, nullptr);
    if (depthBatchIndirectSetLayout) pipeline::destroyDescriptorSetLayout(device, depthBatchIndirectSetLayout, nullptr);
    for (auto handle : {tileDepthPipeline, visibilityPipeline})
      if (handle) pipeline::destroyPipeline(device, handle, nullptr);
    if (visibilityLayout) pipeline::destroyPipelineLayout(device, visibilityLayout, nullptr);
    if (visibilitySetLayout) pipeline::destroyDescriptorSetLayout(device, visibilitySetLayout, nullptr);
    for (auto handle : {worldPass, shadowPass, opaqueResumePass})
      if (handle)
        pipeline::destroyRenderPass(device, handle, nullptr);
    for (auto handle : {sampler, surfaceSampler, skySampler})
      if (handle)
        pipeline::destroySampler(device, handle, nullptr);
  }
  void Renderer::initialize(VkPhysicalDevice physical, VkDevice device, VkRenderPass output,
                            VkExtent2D extent, Options options, bool encodeOutput,
                            pipeline::Service *pipelines, bool hardwareRay,
                            std::shared_ptr<bake::Controller> baking, uint32_t queueFamily,
                            std::shared_ptr<postfx::State> exposure, bool hardwareSrgb,
                            std::shared_ptr<probes::Authoring> authoredReflections,
                            std::shared_ptr<probes::StandaloneCapture> standaloneReflections,
                            bool multiDrawIndirect, bool indirectFirstInstance, bool shaderDrawParameters) {
    if (baking && !baking->compatible(physical, device, pipelines, hardwareRay, queueFamily))
      throw std::invalid_argument("Shared map bake belongs to another device or pipeline service");
    if (authoredReflections && !authoredReflections->compatible(physical, device, pipelines, hardwareRay, queueFamily))
      throw std::invalid_argument("Shared reflection captures belong to another device or pipeline service");
    if (standaloneReflections && !standaloneReflections->compatible(physical, device, pipelines, hardwareRay, queueFamily))
      throw std::invalid_argument("Shared standalone captures belong to another device or pipeline service");
    auto next = std::make_unique<Gpu>();
    next->physical = physical;
    next->device = device;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    next->maxStorageBufferRange = properties.limits.maxStorageBufferRange;
    next->maxComputeGroupsX = properties.limits.maxComputeWorkGroupCount[0];
    if (pipelines) next->localSelectionPreparation = std::make_unique<probes::LocalSelectionPreparation>(physical, device, *pipelines);
    next->extent = extent;
    next->fragmentStatistics = std::make_unique<FragmentStatistics>(physical, device);
    next->options = options;
    next->encodeOutput = encodeOutput;
    next->hardwareSrgb = hardwareSrgb;
    next->capabilities = ray::Provider::capabilities(physical, hardwareRay);
    next->capabilities.forceReflectionResolve = ImageDump::enabled(physical) ||
        std::getenv("REMIX_DEBUG_FORWARD_FORCE_REFLECTION_RESOLVE");
    next->techniquePlan = techniques::resolveResources(options, next->capabilities);
    next->rayLighting.initialize(physical, device, next->techniquePlan, next->capabilities);
    next->statistics.rayGI = next->rayLighting.diffuseStatistics();
    next->statistics.rayReflections = next->rayLighting.reflectionStatistics();
    next->createLayouts();
    next->createTargets();
    next->postProcessing = std::make_unique<postfx::Renderer>();
    next->postProcessing->initialize(physical, device, queueFamily, extent, extent, true, false,
                                     std::move(exposure), postfx::MeterMode::SceneRadiance);
    next->statistics.targetBytes += next->postProcessing->statistics().memoryBytes;
    next->localMaps = std::make_unique<shadows::Maps>();
    next->localMaps->initialize(physical, device, next->shadowPass, options.localShadowLights,
                                options.localShadowResolution);
    next->statistics.targetBytes += next->localMaps->memoryBytes();
    if (next->techniquePlan.reflectionResolve) {
      next->reflections = std::make_unique<Reflections>();
      next->reflections->initialize(physical, device, extent, next->samples, options, next->techniquePlan,
                                    {next->depth->view, next->normalGuide->view, next->reflectanceGuide->view,
                                     next->resolved ? next->resolved->view : next->color->view,
                                     next->resolved ? next->resolved->handle : next->color->handle});
      next->statistics.targetBytes += next->reflections->targetBytes();
    }
    next->viewModelTarget = std::make_unique<viewmodel::Target>();
    next->viewModelTarget->initialize(physical, device, extent, next->samples);
    // Baked direct receivers consume masks independently of incoming GI. Non-live modes retain
    // this capability even when baking is off, since bake-enable can change
    // without target recreation. Unsupported fields retain sparse reads.
    if (next->techniquePlan.bakedAttribution() && !std::getenv("REMIX_DEBUG_DISABLE_PROBE_BATCH")) {
      next->probeVisibility = std::make_unique<probe_batch::Cache>(physical, device);
      next->probeVisibility->prepare();
    }
    if (next->opaqueResumePass && multiDrawIndirect &&
        !next->techniquePlan.inlineReflections && !next->techniquePlan.liveDiffuse() &&
        std::getenv("REMIX_DEBUG_FORWARD_RESIDENT_COLOR")) {
      const char *mode = std::getenv("REMIX_DEBUG_FORWARD_RESIDENT_COLOR_MODE");
      const auto is = [mode](const char *name) { return mode && std::strcmp(mode, name) == 0; };
      next->residentColorPushIndex = is("packed");
      next->residentColorDrawId = is("draw-id") || is("draw-id-single");
      next->residentColorUseArena = !is("shader") && !is("draw-id-single");
      const bool supported = next->residentColorPushIndex ||
          (next->residentColorDrawId ? shaderDrawParameters : indirectFirstInstance);
      if (supported)
        next->residentColorLimit = next->residentColorPushIndex || !next->residentColorUseArena || is("single")
            ? 1 : properties.limits.maxDrawIndirectCount;
    }
    next->createPipelines(output);
    if (options.depthPrepass && next->depthBatchPipeline && multiDrawIndirect &&
        std::getenv("REMIX_DEBUG_FORWARD_DEPTH_BATCH_INDIRECT")) {
      next->depthBatchGpuFrustum = std::getenv("REMIX_DEBUG_FORWARD_DEPTH_BATCH_FRUSTUM") != nullptr;
      next->depthBatchIndirectLimit = uint32_t(std::min({
          uint64_t(properties.limits.maxDrawIndirectCount),
          uint64_t(next->maxComputeGroupsX) * 64,
          uint64_t(next->maxStorageBufferRange / depth_batch::indirectRangeBytes)}));
      if (next->depthBatchIndirectLimit) next->createDepthBatchIndirect();
    }
    if (next->opaqueResumePass) next->createOpaqueVisibility();
    // Completed derived data reuses the ordinary lighting bindings. Changing
    // styles retain their original reconstruction until a matching output is ready.
    if (!std::getenv("REMIX_DEBUG_DISABLE_STYLE_COMPOSITION")) {
      next->styledLighting = std::make_unique<styled_lighting::Cache>(physical, device);
      next->styledLighting->prepare();
    }
    if (options.water) {
      next->waterPass = std::make_unique<water::Pass>();
      next->waterPass->initialize(physical, device, extent, next->samples, next->sceneLayout,
                                  next->materialLayout,
                                  {next->color->view, next->depth->view,
                                   next->resolved ? next->resolved->view : VK_NULL_HANDLE},
                                  {.rayReflections = next->techniquePlan.rayWater,
                                   .liveDiffuse = next->techniquePlan.rayDiffuse(),
                                   .bakedDirect = next->techniquePlan.composesBakedDirect()});
    }
    next->baking =
        baking ? std::move(baking)
               : std::make_shared<bake::Controller>(physical, device, pipelines, hardwareRay, queueFamily);
    if (!standaloneReflections)
      standaloneReflections = std::make_shared<probes::StandaloneCapture>(physical, device, pipelines, hardwareRay, queueFamily);
    if (!authoredReflections)
      authoredReflections = std::make_shared<probes::Authoring>(physical, device, pipelines, hardwareRay, queueFamily);
    next->captureProviders = probes::CaptureProviders(std::move(authoredReflections), std::move(standaloneReflections));
    next->baseTargetBytes = next->statistics.targetBytes;
    m_gpu = std::move(next);
  }
  std::shared_ptr<bake::Controller> Renderer::bakeController() const {
    return m_gpu ? m_gpu->baking : nullptr;
  }
  std::shared_ptr<postfx::State> Renderer::exposureState() const {
    return m_gpu ? m_gpu->postProcessing->state() : nullptr;
  }
  std::shared_ptr<probes::Authoring> Renderer::reflectionAuthoring() const {
    return m_gpu ? m_gpu->captureProviders.authored() : nullptr;
  }
  std::shared_ptr<probes::StandaloneCapture> Renderer::standaloneCaptures() const {
    return m_gpu ? m_gpu->captureProviders.standalone() : nullptr;
  }
  void Renderer::activate(uint32_t slot) {
    // The old renderer may first use the shared controller after the replacement
    // worker's snapshot. Recheck only after queue-idle activation, before fences
    // and retained jobs are advanced by the new renderer.
    m_gpu->captureProviders.activate();
    selectFrame(slot);
    // Queue retirement precedes activation. Preparation workers must not
    // inspect a controller still used by the old renderer.
    m_gpu->publishStatistics();
  }
  void Renderer::selectFrame(uint32_t slot) {
    auto &g = *m_gpu;
    g.slot = slot;
    g.fragmentStatistics->selectFrame(slot);
    g.postProcessing->selectFrame(slot);
    g.baking->selectFrame(slot);
    g.captureProviders.selectFrame(slot);
    g.localSelections.selectFrame(slot);
    if (g.reflections)
      g.reflections->selectFrame(slot);
    g.rayLighting.selectFrame(slot);
    if (g.styledLighting) g.styledLighting->selectFrame(slot);
    g.resetFrame(g.frames.at(slot));
    if (g.otherView) {
      g.swapView();
      if (g.reflections)
        g.reflections->selectFrame(slot);
      g.resetFrame(g.frames.at(slot));
      g.swapView();
    }
    g.retireGeometry();
  }
  void Renderer::Gpu::resetFrame(Frame &frame) {
    frame.probeVisibility.reset();
    frame.styledLighting.reset();
    frame.commands.clear();
    frame.staticCommands.clear();
    frame.terrainCommands.clear();
    frame.waterCommands.clear();
    frame.viewModelCommands.clear();
    frame.viewModelCasters.clear();
    frame.posedGeometry.resize(frame.posedUsed);
    frame.posedUsed = 0;
    frame.waterComposed = false;
    if (frame.pool)
      check(vkResetDescriptorPool(device, frame.pool, 0));
  }
  void Renderer::selectView(uint32_t view) {
    auto &g = *m_gpu;
    view = view ? 1 : 0;
    if (view == g.view)
      return;
    if (!g.otherView)
      g.createOtherView();
    g.swapView();
  }
  uint32_t Renderer::view() const { return m_gpu->view; }
  void Renderer::Gpu::swapView() {
    auto &o = *otherView;
    std::swap(color, o.color);
    std::swap(depth, o.depth);
    std::swap(resolved, o.resolved);
    std::swap(normalGuide, o.normalGuide);
    std::swap(reflectanceGuide, o.reflectanceGuide);
    std::swap(meterMaterial, o.meterMaterial);
    std::swap(resolvedMeterMaterial, o.resolvedMeterMaterial);
    std::swap(worldFramebuffer, o.worldFramebuffer);
    std::swap(reflections, o.reflections);
    std::swap(waterPass, o.waterPass);
    std::swap(viewModelTarget, o.viewModelTarget);
    std::swap(frames, o.frames);
    std::swap(visibilityPool, o.visibilityPool);
    std::swap(depthBatchIndirectPool, o.depthBatchIndirectPool);
    view ^= 1;
  }
  void Renderer::Gpu::createOtherView() {
    otherView = std::make_unique<View>();
    swapView();
    try {
      createTargets(); // the passes exist: the images and framebuffer only
      createViewPasses();
      if (opaqueResumePass)
        allocateVisibilitySets();
      if (depthBatchIndirectPipeline)
        allocateDepthBatchIndirectSets();
      if (reflections)
        reflections->selectFrame(slot);
    } catch (...) {
      swapView();
      destroyOtherView();
      throw;
    }
    swapView();
  }
  void Renderer::Gpu::destroyOtherView() {
    if (!otherView)
      return;
    const bool selected = view != 0;
    if (!selected)
      swapView();
    for (auto &frame : frames) {
      if (frame.residentMaterialPool)
        vkDestroyDescriptorPool(device, frame.residentMaterialPool, nullptr);
      if (frame.chartHighlightCopy) vkDestroyEvent(device, frame.chartHighlightCopy, nullptr);
      if (frame.pool) vkDestroyDescriptorPool(device, frame.pool, nullptr);
    }
    frames = {};
    if (worldFramebuffer) vkDestroyFramebuffer(device, worldFramebuffer, nullptr);
    worldFramebuffer = VK_NULL_HANDLE;
    reflections.reset();
    waterPass.reset();
    viewModelTarget.reset();
    color.reset();
    depth.reset();
    resolved.reset();
    normalGuide.reset();
    reflectanceGuide.reset();
    meterMaterial.reset();
    resolvedMeterMaterial.reset();
    if (visibilityPool) vkDestroyDescriptorPool(device, visibilityPool, nullptr);
    visibilityPool = VK_NULL_HANDLE;
    if (depthBatchIndirectPool) vkDestroyDescriptorPool(device, depthBatchIndirectPool, nullptr);
    depthBatchIndirectPool = VK_NULL_HANDLE;
    swapView(); // view 0's again
    otherView.reset();
  }
  void Renderer::Gpu::createViewPasses() {
    if (techniquePlan.reflectionResolve) {
      reflections = std::make_unique<Reflections>();
      reflections->initialize(physical, device, extent, samples, options, techniquePlan,
                              {depth->view, normalGuide->view, reflectanceGuide->view,
                               resolved ? resolved->view : color->view,
                               resolved ? resolved->handle : color->handle});
      statistics.targetBytes += reflections->targetBytes();
    }
    viewModelTarget = std::make_unique<viewmodel::Target>();
    viewModelTarget->initialize(physical, device, extent, samples);
    if (options.water) {
      waterPass = std::make_unique<water::Pass>();
      waterPass->initialize(physical, device, extent, samples, sceneLayout, materialLayout,
                            {color->view, depth->view, resolved ? resolved->view : VK_NULL_HANDLE},
                            {.rayReflections = techniquePlan.rayWater,
                             .liveDiffuse = techniquePlan.rayDiffuse(),
                             .bakedDirect = techniquePlan.composesBakedDirect()});
    }
  }
  void Renderer::prepare(VkCommandBuffer command, RasterRenderer &resources, float seconds, double animationSeconds) {
    if (!std::isfinite(animationSeconds))
      throw std::invalid_argument("Invalid animation time");
    if (animationSeconds < 0)
      animationSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_gpu->epoch).count();
    Statistics::CpuRecording cpu;
    auto began = std::chrono::steady_clock::now();
    auto step = [&](double &milliseconds) {
      const auto now = std::chrono::steady_clock::now();
      milliseconds = std::chrono::duration<double, std::milli>(now - began).count();
      began = now;
    };
    // A second view (XR's other eye) draws with this frame's shared work:
    // only what is drawn from its camera is recorded again.
    const bool secondary = m_gpu->view != 0;
    if (secondary) {
      auto &frame = m_gpu->frames[m_gpu->slot];
      frame.rayInputs = m_gpu->primaryRayInputs;
      gpu::GpuScope uploadTime(command, "Forward+ frame uploads (second view)");
      m_gpu->prepareFrame(command, resources, animationSeconds, m_gpu->techniquePlan.receiverLighting);
      uploadTime.close();
      Statistics::CpuRecording::OpaqueVisibility secondaryVisibility{};
      m_gpu->recordWorld(command, secondaryVisibility);
      if (m_gpu->reflections) {
        gpu::GpuScope reflectionTime(command, "Forward+ reflection resolve and composition", m_gpu->extent);
        m_gpu->reflections->record(command, m_gpu->slot, frame.data, m_gpu->options, frame.reflectionProbes,
                                   {frame.skyConstants->descriptor(), m_gpu->baking->descriptor(), frame.skyImage},
                                   m_gpu->rayLighting.reflections());
      }
      m_gpu->recordWater(command);
      m_gpu->recordViewModels(command);
      return;
    }
    m_gpu->postProcessing->begin(command);
    gpu::GpuScope bakeTime(command, "Forward+ bake publication and transport");
    // Preset composition: offer shared inputs before diffuse work, then admit
    // reflection work against that transport budget and publication.
    const auto &lightingPlan = m_gpu->techniquePlan.receiverLighting;
    const auto &captureConfig = m_gpu->techniquePlan.captureConfig;
    const auto &capturePolicy = m_gpu->techniquePlan.capturePolicy;
    auto *sceneRequest = m_gpu->captureProviders.requestScene(resources, captureConfig);
    m_gpu->baking->record(command, resources, lightingPlan.baking, m_gpu->options.lightCutoff, sceneRequest);
    const bool sharedCaptures = m_gpu->techniquePlan.sharedCaptures();
    m_gpu->captureProviders.record(command, resources, capturePolicy, captureConfig, sceneRequest,
        sharedCaptures ? m_gpu->baking->reflectionSource() : probes::CaptureSource{},
        sharedCaptures && m_gpu->baking->statistics().state == REMIXAPI_BAKE_READY_EXT);
    m_gpu->prepareLocalReflections(command, resources);
    bakeTime.close();
    step(cpu.bake);
    ray::Provider::FrameInputs rayInputs;
    if (m_gpu->techniquePlan.rayScene)
      rayInputs = m_gpu->rayLighting.prepare(command, resources, m_gpu->options,
                                              animationSeconds, m_gpu->slot);
    auto &frame = m_gpu->frames[m_gpu->slot];
    frame.rayInputs = rayInputs;
    m_gpu->primaryRayInputs = rayInputs;
    step(cpu.liveScene);
    gpu::GpuScope uploadTime(command, "Forward+ frame uploads");
    m_gpu->prepareFrame(command, resources, animationSeconds, lightingPlan);
    cpu.preparation = m_gpu->statistics.cpuRecording.preparation;
    uploadTime.close();
    step(cpu.frame);
    m_gpu->recordWorld(command, cpu.opaqueVisibility);
    step(cpu.world);
    if (m_gpu->reflections) {
      gpu::GpuScope reflectionTime(command, "Forward+ reflection resolve and composition", m_gpu->extent);
      m_gpu->reflections->record(
          command, m_gpu->slot, m_gpu->frames[m_gpu->slot].data, m_gpu->options,
          frame.reflectionProbes,
          {frame.skyConstants->descriptor(), m_gpu->baking->descriptor(), frame.skyImage},
          m_gpu->rayLighting.reflections());
    }
    step(cpu.reflections);
    m_gpu->recordWater(command);
    m_gpu->recordViewModels(command);
    m_gpu->recordExposure(command, resources, seconds);
    // Every reader of the previous build has been recorded. Diagnostic views
    // without guides keep that build.
    if (m_gpu->reflections && m_gpu->techniquePlan.cascadeDiffuse()) {
      const auto guides = m_gpu->reflections->guides();
      if (guides.normals)
        m_gpu->rayLighting.recordCascades(command, {guides.normals, guides.depth, guides.extent},
                                          frame.data, m_gpu->options);
    }
    step(cpu.waterExposure);
    m_gpu->publishStatistics();
    step(cpu.publication);
    m_gpu->statistics.cpuRecording = cpu;
  }
  const Statistics &Renderer::statistics() const { return m_gpu->statistics; }
  const Options &Renderer::options() const { return m_gpu->options; }
  void Renderer::setDisplayOutput(const scene::DisplayOutput &output) { m_gpu->displayOutput = output; }
  bool Renderer::owns(const scene::Draw &draw) const {
    return accepts(draw) || acceptsViewModel(draw) || acceptsSurfaceLayer(draw) ||
           (m_gpu && m_gpu->waterPass && water::accepts(draw));
  }
  void Renderer::updateLighting(const Options &options) {
    if (m_gpu->options == options)
      return;
    if (!m_gpu->options.sameTargets(options))
      throw VK_ERROR_INITIALIZATION_FAILED;
    m_gpu->options = options;
    m_gpu->techniquePlan = techniques::resolveResources(options, m_gpu->capabilities);
  }
  void Renderer::Gpu::ensure(std::unique_ptr<Buffer> &buffer, VkDeviceSize bytes, VkBufferUsageFlags usage,
                             Buffer::Memory memory) {
    if (!buffer || buffer->capacity < bytes) {
      auto next = std::make_unique<Buffer>();
      next->create(physical, device, std::max<VkDeviceSize>(bytes, 256), usage, memory);
      buffer = std::move(next);
    }
  }
  VkDescriptorSet Renderer::Gpu::allocate(Frame &frame, VkDescriptorSetLayout setLayout) {
    const VkDescriptorSetAllocateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                           .descriptorPool = frame.pool,
                                           .descriptorSetCount = 1,
                                           .pSetLayouts = &setLayout};
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(device, &info, &set));
    return set;
  }
} // namespace remix::forward
