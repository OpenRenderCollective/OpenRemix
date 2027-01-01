#include "pathtrace/gpu.h"
#include "pathtrace/shader_code.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <thread>
#include "upscale/ngx.h"

namespace remix {
  using namespace trace::detail;
  void PathTracer::Gpu::destroyIndirect() {
    forgetLightingPipeline(indirectPass.pipeline);
    if (indirectPass.pipeline)
      pipeline::destroyPipeline(device, indirectPass.pipeline, nullptr);
    indirectPass.pipeline = VK_NULL_HANDLE;
    indirectPass.results.reset();
    indirectPass.active = indirectPass.failed = false;
    for (auto &kernel : indirectPass.wavefront) {
      forgetLightingPipeline(kernel);
      if (kernel)
        pipeline::destroyPipeline(device, kernel, nullptr);
      kernel = VK_NULL_HANDLE;
    }
    for (auto &shades : indirectPass.shades)
      for (auto *kernel : {&shades.painted, &shades.plain}) {
        forgetLightingPipeline(*kernel);
        if (*kernel)
          pipeline::destroyPipeline(device, *kernel, nullptr);
        *kernel = VK_NULL_HANDLE;
      }
    indirectPass.paths.reset();
    indirectPass.wavefrontActive = indirectPass.wavefrontFailed = false;
    forgetLightingPipeline(indirectPass.fastPipeline);
    if (indirectPass.fastPipeline)
      pipeline::destroyPipeline(device, indirectPass.fastPipeline, nullptr);
    indirectPass.fastPipeline = VK_NULL_HANDLE;
    indirectPass.fallback.reset();
    indirectPass.fastActive = indirectPass.fastFailed = false;
  }

  void PathTracer::Gpu::configureProfile(const TraceOptions &options) {
    // Isolated profiling can alternate dispatches without rebuilding the scene.
    // The fixture atomically replaces this file before requesting a cache reset.
    if (profileEveryFrame && indirectPass.modeFile && indirectPass.controlReset != options.sharcReset) {
      indirectPass.controlReset = options.sharcReset;
      if (auto *file = std::fopen(indirectPass.modeFile, "r")) {
        const int mode = std::fgetc(file);
        if (mode == '0' || mode == '1' || mode == 'a')
          indirectPass.mode = mode == '0' ? 0u : mode == '1' ? 2u : 1u;
        if (std::fgetc(file) == ',') {
          const int placement = std::fgetc(file);
          if (placement == '0' || placement == '1')
            deviceLocalScene = placement == '1';
        }
        std::fclose(file);
      }
    }
  }

  void PathTracer::Gpu::configureIndirect(Frame &frame, const TraceOptions &options, bool querySharc) {
    indirectPass.active = indirectPass.wavefrontActive = indirectPass.fastActive = false;
    // Mode 1 (auto): only where the combined kernel's registers made it pay.
    const bool planned = indirectPlanned(options) &&
                         !(indirectPass.mode == 1 &&
                           (rrActive() || !denoiser || !postSplit || !splitLightingActive || !localIlluminationActive ||
                            (options.pbrLocalReuse && options.localDirectClamp == 0 && options.indirectClamp == 0) ||
                            querySharc || options.separateLocalLighting != 3));
    // Consumer base pipelines exist once the transport does.
    if (!planned && !indirectPass.results)
      return;
    // As wavefront kernels the pass needs no single kernel. When the option is
    // turned off in a running renderer, the kernels run on until that one has
    // compiled: without either the frame would have no bounce light.
    const auto &shades = indirectPass.shades[indirectPass.queues];
    const bool kernelsReady = denoiser && options.samples == 1 && !indirectPass.wavefrontFailed && shades.painted &&
                              shades.plain && indirectPass.wavefront[0];
    bool wavefront = denoiser && wavefrontPlanned(options);
    try {
      // The transport exists whenever a consumer base pipeline may run, with
      // or without its producer (rendering.cpp clears it then): also after
      // the pass is turned off (sparse rendering, no bounces), while the
      // opaque pass's inline variant compiles. Without it the consumer reads
      // through a null address: a GPU context-switch timeout (Xid 109).
      const VkDeviceSize bytes = VkDeviceSize(extent.width) * extent.height * 16;
      if (!indirectPass.results || indirectPass.results->size < bytes) {
        auto next = buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
        if (indirectPass.results)
          retiredBuffers.push_back(std::move(indirectPass.results));
        indirectPass.results = std::move(next);
      }
      frame.indirectResults = indirectPass.results->address;
      if (!planned)
        return;
      // Normally part of the lighting batch (beginFrame, createRawPipelines);
      // here for a configuration that gained the pass later.
      if (!indirectPass.pipeline && !wavefront)
        try {
          createLightingPipelines({{lightingStage(denoiser ? trace::Stage::indirectTemporal : trace::Stage::indirect),
                                    denoiser ? temporalLayout : layout, &indirectPass.pipeline, true}});
        } catch (VkResult error) {
          if (error != VK_NOT_READY || !kernelsReady)
            throw;
          wavefront = true;
        }
      indirectPass.active = true;
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error == VK_NOT_READY) {
        // Compiling, with nothing to stand in: the opaque pass's inline
        // variant once that has compiled, no bounce light before.
        if (!indirectPass.missingSaid)
          std::fprintf(stderr, "Separate indirect pass still compiling; the picture has no bounce light until it or "
                               "inline tracing is ready\n");
        indirectPass.missingSaid = true;
        return;
      }
      indirectPass.failed = true;
      std::fprintf(stderr, "Separate indirect pass unavailable (%d); using inline tracing\n", int(error));
      return;
    }
    configureWavefront(frame, options, wavefront);
    // (Without the single kernel to fall back to: only while the kernels'
    // batch, awaited with the lighting passes, was made for other options.)
    if (!indirectPass.wavefrontActive && !indirectPass.pipeline) {
      indirectPass.active = false;
      if (!indirectPass.missingSaid)
        std::fprintf(stderr, "Separate indirect pass still compiling; the picture has no bounce light until it or "
                             "inline tracing is ready\n");
      indirectPass.missingSaid = true;
    }
    configureIndirectFast(frame, options, querySharc);
  }

  // Its kernels, selected like the pass (selectLightingPipeline).
  // Only those the choice of queues (IndirectPass::queueChoice) launches: the
  // shade kernels that leave their shadow rays to a queue or those that do
  // not, never both, and each compiled with the queues it takes from.
  std::vector<PathTracer::Gpu::LightingRequest> PathTracer::Gpu::wavefrontRequests(uint32_t queues) {
    using trace::Stage;
    const bool shadows = queues & 1u, locals = queues & 2u, peels = queues & 4u;
    std::vector<LightingRequest> requests;
    const auto kernel = [&](Stage stage, VkPipeline &out, uint32_t variant = 0, bool start = false) {
      requests.push_back({.stage = lightingStage(stage),
                          .layout = temporalLayout,
                          .out = &out,
                          .supportsSplitPrimary = start,
                          .queues = variant});
    };
    auto &kernels = indirectPass.wavefront;
    kernel(Stage::wavefrontStartTemporal, kernels[0], 0, true);
    kernel(Stage::wavefrontTraceTemporal, kernels[1]);
    kernel(Stage::wavefrontFinishTemporal, kernels[3]);
    kernel(Stage::wavefrontTailTemporal, kernels[4]);
    if (shadows)
      kernel(Stage::wavefrontShadowTemporal, kernels[5]);
    kernel(Stage::wavefrontSkyTemporal, kernels[7]);
    auto &shades = indirectPass.shades[queues];
    const uint32_t local = locals ? uint32_t(variantLocalQueue) : 0u;
    kernel(shadows ? Stage::wavefrontShadeDeferTemporal : Stage::wavefrontShadeTemporal, shades.painted,
           local | (peels ? uint32_t(variantPeelQueue) : 0u));
    kernel(shadows ? Stage::wavefrontShadeDeferPlainTemporal : Stage::wavefrontShadePlainTemporal, shades.plain, local);
    // The bounces' dispatch arguments: one invocation, no lighting.
    requests.push_back({Stage::wavefrontArgs, temporalLayout, &kernels[10], false, false, false, false});
    // The local light queue's kernel (no cache query: one stage).
    if (locals)
      kernel(Stage::wavefrontLightsTemporal, kernels[11]);
    // The paint peel queue's kernel.
    if (peels)
      kernel(Stage::wavefrontPeelTemporal, kernels[12]);
    return requests;
  }

  // The wavefront form of the separate pass (TraceOptions::wavefrontIndirect):
  // its kernels compile with the lighting passes, or in the background when
  // it is turned on later; the single kernel, if there is one, or the kernels
  // of the queues chosen before run until all have.
  void PathTracer::Gpu::configureWavefront(Frame &frame, const TraceOptions &options, bool wanted) {
    auto &pass = indirectPass;
    if (!wanted) {
      if (!options.wavefrontIndirect && pass.paths)
        retiredBuffers.push_back(std::move(pass.paths));
      return;
    }
    try {
      const uint32_t choice = pass.queueChoice(options);
      try {
        createLightingPipelines(wavefrontRequests(choice));
        pass.queues = choice;
      } catch (VkResult error) {
        const auto &shades = pass.shades[pass.queues];
        if (error != VK_NOT_READY || pass.queues == choice || !shades.painted || !shades.plain)
          throw;
        // The queues were changed: those before run on.
      }
      const bool shadows = pass.queues & 1u, locals = pass.queues & 2u, peels = pass.queues & 4u;
      const VkDeviceSize pixels = VkDeviceSize(extent.width) * extent.height;
      // Sized to the extent and the shadow queue: a smaller need (the queue
      // turned off) gives the memory back (buffers are whole 4 KiB pages).
      const VkDeviceSize bytes =
          pass.wavefrontBytes(pixels, shadows, std::clamp(options.skySamples, 1u, 16u), locals, peels);
      if (!pass.paths || pass.paths->size < bytes || pass.paths->size >= bytes + 4096) {
        auto next = buffer(bytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           false);
        if (pass.paths)
          retiredBuffers.push_back(std::move(pass.paths));
        pass.paths = std::move(next);
      }
      frame.wavefrontPaths = pass.paths->address;
      frame.wavefrontStride = uint32_t(pixels);
      // Bit 1: the local light queue's vertex records are allocated; bit 2:
      // the paint peel queue's.
      frame.wavefrontFlags = pass.queues;
      pass.wavefrontActive = true;
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error == VK_NOT_READY)
        return; // compiling: the single kernel meanwhile
      pass.wavefrontFailed = true; // (the next frame asks for the single kernel)
      std::fprintf(stderr, "Wavefront indirect pass unavailable (%d); using the single kernel\n", int(error));
    }
  }

  // Lean bounce-1 SHARC fast-path pass (pathtrace.comp INDIRECT_FAST_PASS):
  // handles raster-primary bounce-0 SHARC hits in a small register-light kernel
  // and compacts remaining pixels into `fallback` for indirect-dispatched
  // sharcIndirectTemporal. Compiles asynchronously off the activation batch.
  void PathTracer::Gpu::configureIndirectFast(Frame &frame, const TraceOptions &options, bool querySharc) {
    auto &pass = indirectPass;
    if (!denoiser || !querySharc || software || options.wavefrontIndirect || options.samples != 1 ||
        options.bounces == 0 || pass.fastFailed) {
      if (pass.fallback && (options.wavefrontIndirect || !querySharc))
        retiredBuffers.push_back(std::move(pass.fallback));
      return;
    }
    try {
      if (!pass.fastPipeline)
        createLightingPipelines({{trace::Stage::sharcIndirectFastTemporal, temporalLayout, &pass.fastPipeline, false,
                                  false, false, false, false, true}});
      const VkDeviceSize pixels = VkDeviceSize(extent.width) * extent.height;
      const VkDeviceSize bytes = 16 + ((pixels + 3) / 4) * 16;
      if (!pass.fallback || pass.fallback->size < bytes) {
        auto next = buffer(bytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           false);
        if (pass.fallback)
          retiredBuffers.push_back(std::move(pass.fallback));
        pass.fallback = std::move(next);
      }
      frame.indirectFallback = pass.fallback->address;
      pass.fastActive = true;
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error == VK_NOT_READY)
        return; // compiling in background: single indirect kernel meanwhile
      pass.fastFailed = true;
      std::fprintf(stderr, "Indirect SHARC fast pass unavailable (%d); using the single kernel\n", int(error));
    }
  }

  void PathTracer::Gpu::destroyPost() {
    if (denoiser) {
      auto shadows = denoiser->shadowStatistics();
      shadowFrames += shadows.renderedFrames;
      shadowResets += shadows.historyResets;
      auto s = denoiser->statistics();
      historyResets += s.historyResets;
      denoisedFrames += s.renderedFrames;
      postPeakMemory = std::max(postPeakMemory, s.peakMemoryBytes);
    }
    destroyIndirect();
    destroySharc(true);
    forgetLightingPipeline(frontGuidesCompute);
    if (frontGuidesCompute)
      pipeline::destroyPipeline(device, frontGuidesCompute, nullptr);
    frontGuidesCompute = VK_NULL_HANDLE;
    forgetLightingPipeline(psrCompute);
    if (psrCompute)
      pipeline::destroyPipeline(device, psrCompute, nullptr);
    psrCompute = VK_NULL_HANDLE;
    forgetLightingPipeline(psrShadeCompute);
    if (psrShadeCompute)
      pipeline::destroyPipeline(device, psrShadeCompute, nullptr);
    psrShadeCompute = VK_NULL_HANDLE;
    forgetLightingPipeline(singleTemporalTransparencyCompute);
    if (singleTemporalTransparencyCompute)
      pipeline::destroyPipeline(device, singleTemporalTransparencyCompute, nullptr);
    singleTemporalTransparencyCompute = VK_NULL_HANDLE;
    forgetLightingPipeline(sheetTemporalCompute);
    if (sheetTemporalCompute)
      pipeline::destroyPipeline(device, sheetTemporalCompute, nullptr);
    sheetTemporalCompute = VK_NULL_HANDLE;
    // The plain composition of sheet tiles is built on the temporal layout too.
    forgetLightingPipeline(sheetTiles.plainTemporal);
    if (sheetTiles.plainTemporal)
      pipeline::destroyPipeline(device, sheetTiles.plainTemporal, nullptr);
    sheetTiles.plainTemporal = VK_NULL_HANDLE;
    forgetLightingPipeline(sheetTiles.frontTemporal);
    if (sheetTiles.frontTemporal)
      pipeline::destroyPipeline(device, sheetTiles.frontTemporal, nullptr);
    sheetTiles.frontTemporal = VK_NULL_HANDLE;
    forgetLightingPipeline(temporalTransparencyCompute);
    forgetLightingPipeline(temporalCompute);
    forgetLightingPipeline(confidenceCompute);
    forgetLightingPipeline(splitDirectCompute);
    for (auto *pipeline : {&restir.initial, &restir.spatial}) {
      forgetLightingPipeline(*pipeline);
      if (*pipeline)
        pipeline::destroyPipeline(device, *pipeline, nullptr);
      *pipeline = VK_NULL_HANDLE;
    }
    restir.active = restir.historyValid = false;
    if (splitDirectCompute)
      pipeline::destroyPipeline(device, splitDirectCompute, nullptr);
    splitDirectCompute = VK_NULL_HANDLE;
    if (temporalTransparencyCompute)
      pipeline::destroyPipeline(device, temporalTransparencyCompute, nullptr);
    temporalTransparencyCompute = VK_NULL_HANDLE;
    if (temporalCompute)
      pipeline::destroyPipeline(device, temporalCompute, nullptr);
    if (confidenceCompute)
      pipeline::destroyPipeline(device, confidenceCompute, nullptr);
    if (temporalLayout)
      pipeline::destroyPipelineLayout(device, temporalLayout, nullptr);
    temporalCompute = confidenceCompute = VK_NULL_HANDLE;
    temporalLayout = VK_NULL_HANDLE;
    denoiser.reset();
    postAttempted = false;
    prewarmConfigurationsPending = false;
    postFailure.clear();
  }
  void PathTracer::Gpu::beginFrame(const TraceOptions &options) {
    // A changed variant setting: prewarm the scene's variants for its value.
    const bool variantSettings = lightingOptions.shadowEarlyOut != options.shadowEarlyOut ||
                                 lightingOptions.localGuiding != options.localGuiding ||
                                 lightingOptions.separateLocalLighting != options.separateLocalLighting ||
                                 std::max(lightingOptions.emissiveCandidates, lightingOptions.sphereCandidates) !=
                                     std::max(options.emissiveCandidates, options.sphereCandidates);
    lightingOptions = options;
    // After this frame's own requests (rendering.cpp), so they get workers first.
    prewarmPending |= variantSettings;
    retiredPreviousVertices.clear(); // beginFrame runs after the previous submission fence.
    const auto &caps = postCapabilities;
    const bool reblur = options.denoiser && !options.accumulate && !options.sharcDebug && caps.reblurShSupported;
    const bool taa = options.taa && !upscaler && !options.accumulate && !options.sharcDebug && caps.taaSupported;
    bool sigma = options.sigma && !options.accumulate && !options.sharcDebug && sigmaCapable;
    bool local = !rrActive() && localSeen && (reblur || taa || sigma || upscaler);
    const bool localLimited = local && !localCapable[sigma];
    if (localLimited) {
      // Raw local light must never be multiplied by the sun's shadow mask.
      sigma = false;
      local = localCapable[0];
    }
    const bool localDenoise = local && options.localDenoiser && reblur;
    // Scene discoveries replace this contract through runtime preparation.
    // The active renderer keeps combined lighting while its replacement compiles.
    const bool split = local && options.separateLocalLighting != 0 && (preparedEmissive || options.restir) &&
                       denoise::localSupported(physical, sigma, true);
    const bool combinedDirect = split && options.separateLocalLighting == 3;
    if (reblur != postReblur || taa != postTaa || sigma != postSigmaRequested || local != postLocalRequested ||
        localDenoise != postLocalDenoiseRequested || split != postSplitRequested ||
        combinedDirect != postCombinedDirect) {
      if (!preparing)
        check(vkDeviceWaitIdle(device));
      destroyPost();
      postReblur = reblur;
      postTaa = taa;
      postSigma = postSigmaRequested = sigma;
      postLocal = postLocalRequested = local;
      postLocalDenoise = postLocalDenoiseRequested = localDenoise;
      postSplit = postSplitRequested = split;
      // A combined signal cannot reuse a history that held only one family.
      postCombinedDirect = combinedDirect;
      history.clear();
    }
    if (!postAttempted)
      postFailure.clear();
    if (localLimited)
      postFailure = "Insufficient descriptors for separate local and sun signals; SIGMA is disabled";
    if (local && options.separateLocalLighting && (preparedEmissive || options.restir) && !split)
      postFailure =
          options.separateLocalLighting == 3
              ? "Insufficient descriptors for a separate combined-light pass; inline combined lighting active"
              : "Insufficient descriptors for separate torch/emissive histories; combined local lighting active";
    if ((options.denoiser && !caps.reblurShSupported) || (options.taa && !caps.taaSupported))
      postFailure = caps.unavailableReason;
    if ((!reblur && !taa && !sigma && !upscaler && !options.neuralUplift) || postAttempted)
      return;
    postSigma = sigma;
    postLocal = local;
    postLocalDenoise = localDenoise;
    postSplit = split;
    // Pipelines still compiling on the workers (VK_NOT_READY off a worker,
    // also from the denoiser's own passes) are waited for, every feature
    // kept: taken as a failure, that dropped split local lighting or the
    // denoiser and upscaler for good.
    const auto compileDeadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
      postAttempted = true;
      std::string failure;
      bool compiling = false;
      try {
        auto next = std::make_unique<denoise::Renderer>();
        next->initialize(physical, device, extent, reblur, queueFamily, postSigma, postLocal, postLocalDenoise,
                         postSplit, rrActive(), options.validation, options.separateLocalLighting == 1,
                         rrActive() && caps.reblurShSupported);
        VkDescriptorSetLayout layouts[] = {setLayout, next->inputLayout()};
        // The same push ranges as `layout`, so both families' dispatches
        // take the pushed per-dispatch switches.
        VkPipelineLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 2,
                                      .pSetLayouts = layouts,
                                      .pushConstantRangeCount = uint32_t(std::size(pushRanges)),
                                      .pPushConstantRanges = pushRanges};
        check(pipeline::createPipelineLayout(device, &li, nullptr, &temporalLayout));
        // One batch: the temporal lighting passes compile concurrently.
        const bool separateIndirect = indirectPlanned(options);
        const TemporalTargets targets{&indirectPass.pipeline,
                                      &temporalCompute,
                                      &temporalTransparencyCompute,
                                      &frontGuidesCompute,
                                      &psrCompute,
                                      &psrShadeCompute,
                                      &singleTemporalTransparencyCompute,
                                      &sheetTemporalCompute,
                                      &splitDirectCompute,
                                      &restir.initial,
                                      &restir.spatial,
                                      &confidenceCompute};
        auto requests = temporalRequests(postSplit, postSigma, postLocal, postSplit && options.restir, reblur,
                                         separateIndirect, targets);
        // The camera fog pass (the base layout's, as without the denoiser):
        // the composition stages compose no media without it.
        requests.push_back({trace::Stage::cameraFog, layout, &cameraFogCompute, false, false, false, false});
        // Prefetch sheet-tile composition passes on idle workers during Wave 1
        // so Frame 1 gets them without waiting (never blocks activation).
        if (options.sheetTiles) {
          requests.push_back(
              {trace::Stage::sheetTiles, layout, &sheetTiles.classify, false, false, false, false, false, true});
          requests.push_back({trace::Stage::plainCompositionTemporal, temporalLayout, &sheetTiles.plainTemporal, false,
                              false, false, false, false, true});
          requests.push_back({trace::Stage::frontCompositionTemporal, temporalLayout, &sheetTiles.frontTemporal, false,
                              false, false, false, false, true});
        }
        // The wavefront kernels compile with the pass they replace.
        if (separateIndirect && options.wavefrontIndirect && options.samples == 1)
          for (const auto &request : wavefrontRequests(indirectPass.queueChoice(options)))
            requests.push_back(request);
        awaitLightingPipelines(requests);
        prewarmConfigurationsPending = lightingOptions.precompileConfigurations;
        denoiser = std::move(next);
        return;
      } catch (VkResult r) {
        if (preparing)
          throw;
        if (r == VK_ERROR_DEVICE_LOST)
          throw;
        compiling = r == VK_NOT_READY && std::chrono::steady_clock::now() < compileDeadline;
        failure = "Temporal resource initialization failed (Vulkan " + std::to_string(r) + ")";
      } catch (const std::exception &e) {
        if (preparing)
          throw;
        failure = std::string("Temporal initialization failed: ") + e.what();
      }
      if (compiling) {
        destroyPost();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        --attempt;
        continue;
      }
      const bool retry = postSplit || postLocalDenoise || postLocal || postSigma;
      const bool dropSplit = postSplit;
      const bool dropDenoise = postLocalDenoise;
      destroyPost();
      if (dropSplit) {
        postSplit = false;
        postFailure = failure + "; combined local lighting active";
      } else if (dropDenoise) {
        postLocalDenoise = false;
        postFailure = failure + "; local lights use unfiltered radiance";
      } else {
        postLocal = postSigma = false;
        postSplit = false;
        postFailure = failure + (retry ? "; local and sun lighting are unfiltered" : "; raw tracing remains active");
      }
      postAttempted = true;
      if (!retry)
        break;
    }
  }

  void PathTracer::setNgx(std::shared_ptr<upscale::Ngx> ngx) { m_gpu->ngx = std::move(ngx); }
  upscale::Backend PathTracer::Gpu::selectBackend() const {
    auto allowed = [&](upscale::Backend b) { return !(failedBackends & (1u << uint32_t(b))); };
    if (requestedBackend == upscale::Backend::Fsr31 || requestedBackend == upscale::Backend::Xess)
      return allowed(requestedBackend) ? requestedBackend : upscale::Backend::Native;
    if (requestedBackend == upscale::Backend::Native || !ngx)
      return upscale::Backend::Native;
    const auto caps = ngx->capabilities();
    if (rrRequested && caps.rr && allowed(upscale::Backend::DlssRr))
      return upscale::Backend::DlssRr;
    if (caps.sr && allowed(upscale::Backend::DlssSr))
      return upscale::Backend::DlssSr;
    return upscale::Backend::Native;
  }
  TraceOptions PathTracer::Gpu::effectiveOptions(TraceOptions options) const {
    options.volumetricUpAxis = upAxis.resolve(options.volumetricUpAxis);
    if (rrActive()) {
      options.denoiser = options.localDenoiser = options.sigma = options.taa = false;
      options.blueNoiseShadows = options.blueNoiseLocalLights = false;
      options.waterIndirectReuse = options.pbrLocalReuse = false;
      // The shared family budget remains a combined budget. Per-family mode
      // retains both configured budgets and samples both families at every pixel.
      if (options.separateLocalLighting == 1 || options.separateLocalLighting == 3)
        options.separateLocalLighting = 0;
    }
    return options;
  }
  void PathTracer::prepareConfiguration(const TraceOptions &options, bool perspective, bool local, bool emissive,
                                        uint32_t failedBackends, const std::string &failure) {
    auto &g = *m_gpu;
    g.preparedPerspective = perspective;
    g.preparedLocal = local;
    g.preparedEmissive = emissive;
    g.requestedUpscaler = options.upscaler;
    g.fsrQuality = options.upscaler == upscale::Mode::Fsr31  ? options.fsrQuality
                   : options.upscaler == upscale::Mode::Xess ? options.xessQuality
                                                             : options.dlssQuality;
    g.rrRequested = options.dlssRayReconstruction;
    g.rrCnnRequested = options.dlssRayReconstructionModel == 1;
    g.rrPresetRequested = options.dlssRayReconstructionPresetOverride ? options.dlssRayReconstructionPreset : 0;
    g.lightingScaleRequested = options.lightingScale;
    g.failedBackends = failedBackends;
    g.fsrFailure = failure;
    // Schedule every pass's lighting pipelines before awaiting any of them.
    g.deferLighting = true;
    struct Defer {
      Gpu &g;
      ~Defer() { g.deferLighting = false; }
    } defer{g};
    g.configureFrame(options, perspective, local);
    g.finishLightingPipelines();
  }
  bool PathTracer::finishPreparation(VkQueue queue) {
    auto &g = *m_gpu;
    if (g.upscaler && !g.upscaler->finishInitialization(queue))
      return false;
    g.preparing = false;
    return true;
  }
  void PathTracer::finishReconstruction(VkQueue queue) {
    auto &g = *m_gpu;
    if (g.upscaler)
      g.upscaler->finishInitialization(queue);
  }
  void PathTracer::beginFrame(const TraceOptions &options, const RasterRenderer &) {
    auto &g = *m_gpu;
    g.configureFrame(options, g.preparedPerspective, g.preparedLocal);
  }
  void PathTracer::Gpu::configureFrame(const TraceOptions &options, bool perspective, bool local) {
    auto &g = *this;
    const bool eligible = !options.accumulate && !options.sharcDebug && g.postCapabilities.taaSupported && perspective;
    const auto backend = !eligible || options.upscaler == upscale::Mode::Off ? upscale::Backend::Native
                         : options.upscaler == upscale::Mode::Fsr31          ? upscale::Backend::Fsr31
                         : options.upscaler == upscale::Mode::Xess           ? upscale::Backend::Xess
                                                                             : upscale::Backend::DlssSr;
    const auto quality = options.upscaler == upscale::Mode::Fsr31  ? options.fsrQuality
                         : options.upscaler == upscale::Mode::Xess ? options.xessQuality
                                                                   : options.dlssQuality;
    const bool rrCnn = options.dlssRayReconstructionModel == 1;
    const uint32_t rrPreset = options.dlssRayReconstructionPresetOverride ? options.dlssRayReconstructionPreset : 0;
    bool changed = options.upscaler != g.requestedUpscaler || quality != g.fsrQuality ||
                   options.dlssRayReconstruction != g.rrRequested;
    if (changed) {
      g.failedBackends = 0;
      g.fsrFailure.clear();
    }
    changed |= backend != g.requestedBackend;
    changed |= options.lightingScale != g.lightingScaleRequested;
    g.lightingScaleRequested = options.lightingScale;
    // A model or preset change recreates Ray Reconstruction only.
    changed |= options.dlssRayReconstruction && backend == upscale::Backend::DlssSr &&
               (rrCnn != g.rrCnnRequested || rrPreset != g.rrPresetRequested);
    g.requestedUpscaler = options.upscaler;
    g.requestedBackend = backend;
    g.fsrQuality = quality;
    g.rrRequested = options.dlssRayReconstruction;
    g.rrCnnRequested = rrCnn;
    g.rrPresetRequested = rrPreset;
    if (changed || !g.extent.width)
      g.createTarget();
    if (options.upscaler != upscale::Mode::Off && !options.accumulate && !options.sharcDebug) {
      if (!g.postCapabilities.taaSupported)
        g.fsrFailure = g.postCapabilities.unavailableReason;
      else if (!perspective)
        g.fsrFailure = "Reconstruction requires a finite perspective world camera";
      else if (!g.upscaler && g.fsrFailure.empty() && g.ngx)
        g.fsrFailure = g.ngx->capabilities().reason;
      else if (g.upscaler && options.dlssRayReconstruction &&
               g.upscaler->statistics().backend == upscale::Backend::DlssSr && g.fsrFailure.empty())
        g.fsrFailure = g.ngx->capabilities().reason;
    }
    g.localSeen |= local;
    g.beginFrame(g.effectiveOptions(options));
    if (g.upscaler && !g.denoiser) {
      const auto failure = g.postFailure;
      g.failedBackends = ~0u;
      g.createTarget();
      g.fsrFailure = failure + "; reconstruction guide resources unavailable";
      g.beginFrame(options);
    }
    if (!g.denoiser)
      g.createRawPipelines();
    g.beginSharc(g.effectiveOptions(options));
    if (g.denoiser)
      g.denoiser->selectFrame(g.frameIndex);
    if (g.upscaler)
      g.upscaler->selectFrame(g.frameIndex);
  }
  PathTracer::FrameGenerationInputs PathTracer::frameGeneration() const { return m_gpu->frameGeneration; }
  upscale::Statistics PathTracer::upscalingStatistics() const {
    const auto &g = *m_gpu;
    auto result = g.upscaler ? g.upscaler->statistics() : upscale::Statistics{};
    result.requested = g.requestedUpscaler;
    result.render = g.extent;
    result.display = g.displayExtent;
    if (g.ngx) {
      auto caps = g.ngx->capabilities();
      result.srSupported = caps.sr;
      result.rrSupported = caps.rr;
      result.sdkAvailable = caps.sdk;
      result.rrCnnPackaged = caps.rrCnnPackaged;
      result.rrCnn = caps.rrCnn;
    }
    result.rrPreset = g.rrPresetCreated;
    result.rrNote = g.rrModelNote;
    result.failures += g.reconstructionFailures;
    result.frames += g.reconstructedFrames;
    result.resets += g.reconstructionResets;
    if (result.failure.empty())
      result.failure = g.fsrFailure;
    return result;
  }
  upscale::NeuralUpliftStatistics PathTracer::neuralUpliftStatistics() const {
    const auto &g = *m_gpu;
    if (g.neuralUplift)
      return g.neuralUplift->statistics();
    upscale::NeuralUpliftStatistics stats{};
    stats.supported = upscale::NeuralUplift::isSupported();
    stats.statusReason = stats.supported ? "inactive" : upscale::NeuralUplift::notSupportedReason();
    return stats;
  }
  VkRenderPass PathTracer::skyPass() const { return m_gpu->skyPass; }
  void PathTracer::submitted() {
    auto &g = *m_gpu;
    if (!g.rendered)
      return;
    g.rendered = false;
    if (g.localGuidingActive) {
      g.lightGuiding.writeIndex ^= 1;
      g.lightGuiding.valid = true;
      ++g.lightGuiding.stats.renderedFrames;
    }
    if (g.skyGuiding.active) {
      g.skyGuiding.writeIndex ^= 1;
      g.skyGuiding.valid = true;
    }
    if (g.pbrReuse.active) {
      g.pbrReuse.writeIndex ^= 1;
      g.pbrReuse.valid = true;
    }
    g.history.commit();
    // The static set's history: this prepared frame is now the committed one.
    g.statics.committed(g.prepareSerial, g.retiredStates);
    if ((g.upscaler || g.currentTraceOptions.neuralUplift) && g.reconstructionWarmFrames < 128)
      ++g.reconstructionWarmFrames;
    if (g.sharc.stats.active && g.sharc.hasReceivers) {
      ++g.sharc.stats.renderedFrames;
      ++g.sharc.warmFrames;
    }
    g.retiredPreviousVertices = std::move(g.previousVertices);
    g.previousVertices = std::move(g.pendingVertices);
    // Preserve the submitted transform exactly. Inverting its rounded inverse
    // introduces false motion even for a stationary camera, especially far
    // from the world origin.
    g.previousCamera = g.pendingCamera;
    g.previousView = g.temporalFrame.view;
    g.previousProjection = g.pendingProjection;
    std::copy_n(g.temporalFrame.jitter, 2, g.previousJitter);
    g.previousSeed = uint32_t(g.sequence - 1);
    g.previousTime = g.pendingTime;
    std::copy_n(g.pendingSun, 9, g.previousSun);
    if (g.denoiser)
      g.denoiser->submitted();
  }
  remixapi_LocalLightStatisticsEXT PathTracer::localLightStatistics() const {
    const auto &g = *m_gpu;
    remixapi_LocalLightStatisticsEXT result{.structSize = sizeof(result)};
    result.lightCount = uint32_t(g.lightBvh.emitters().size());
    result.activeLights = g.lightBvh.active;
    result.nodeCount = uint32_t(g.lightBvh.nodes().size());
    result.treeDepth = g.lightBvh.depth;
    result.generation = g.lightBvh.generation;
    result.builds = g.lightBvh.builds;
    result.refits = g.lightBvh.refits;
    result.memoryBytes = (g.lightNodes ? g.lightNodes->size : 0) + (g.lightEmitters ? g.lightEmitters->size : 0);
    for (auto *buffer : {g.torchNodes.get(), g.torchEmitters.get(), g.emissiveNodes.get(), g.emissiveEmitters.get()})
      result.memoryBytes += buffer ? buffer->size : 0;
    // Visibility culling: lights with a cluster (low 16 bits) and lights
    // unrestricted by it (high 16 bits); 0 when no partition is active.
    if (g.lightVisibility.table())
      result.reserved =
          std::min(g.lightVisibility.clustered, 0xffffu) | std::min(g.lightVisibility.unrestricted, 0xffffu) << 16;
    result.memoryBytes += (g.cameraCulling.nodes ? g.cameraCulling.nodes->size : 0) +
                          (g.cameraCulling.leaves ? g.cameraCulling.leaves->size : 0);
    result.memoryBytes += (g.visibilityNodes ? g.visibilityNodes->size : 0) +
                          (g.visibilityLeaves ? g.visibilityLeaves->size : 0) +
                          (g.visibilityTable ? g.visibilityTable->size : 0);
    result.cpuUpdateMilliseconds = g.lightBvh.updateMilliseconds;
    if (g.splitLightingActive)
      result.cpuUpdateMilliseconds += g.torchBvh.updateMilliseconds + g.emissiveBvh.updateMilliseconds;
    result.denoiserActive = g.denoiser && g.postLocalDenoise;
    if (g.denoiser) {
      result.gpuTimingsAvailable = g.denoiser->statistics().gpuTimingsAvailable;
      result.gpuDenoiseMilliseconds = g.denoiser->localMilliseconds();
    }
    std::strncpy(result.unavailableReason, g.postFailure.c_str(), sizeof(result.unavailableReason) - 1);
    return result;
  }
  remixapi_CameraCullingStatisticsEXT PathTracer::cameraCullingStatistics() const {
    return m_gpu->cameraCulling.statistics;
  }
  remixapi_LocalLightSetStatisticsEXT PathTracer::localLightSetStatistics() const {
    const auto &g = *m_gpu;
    const auto &tree = g.lightBvh;
    const auto &table = g.lightVisibility;
    remixapi_LocalLightSetStatisticsEXT result{.structSize = sizeof(result)};
    result.lastBuildReason = tree.lastBuildReason;
    result.staticLights = tree.staticLights;
    result.dynamicLights = tree.dynamicLights;
    result.retiredSlots = tree.retiredSlots;
    result.dynamicInstanceLights = tree.instanceLights;
    result.emittingInstances = g.emittingInstances;
    result.dynamicEmittingInstances = g.dynamicEmittingInstances;
    result.builds = tree.builds;
    result.refits = tree.refits;
    result.dynamicBuilds = tree.dynamicBuilds;
    static_assert(REMIXAPI_LOCAL_LIGHT_BUILD_REASONS_EXT == scene::LightBvh::ReasonCount);
    std::copy_n(tree.buildReasons, scene::LightBvh::ReasonCount, result.buildsByReason);
    if (table.table()) {
      result.tableBytes = table.table()->size() * sizeof(uint32_t);
      result.tableNodes = table.tableNodes();
    }
    result.tableBuilds = table.tableBuilds;
    result.tableUploads = g.visibilityTableUploads;
    result.tableMilliseconds = table.tableMilliseconds;
    result.tableTotalMilliseconds = table.tableTotalMilliseconds;
    result.buildMilliseconds = tree.buildMilliseconds;
    result.buildTotalMilliseconds = tree.buildTotalMilliseconds;
    result.updateMilliseconds = g.lightUpdateMilliseconds;
    result.updatePeakMilliseconds = std::max(g.lightUpdatePeak[0], g.lightUpdatePeak[1]);
    return result;
  }
  remixapi_LocalLightGuidingStatisticsEXT PathTracer::localLightGuidingStatistics() const {
    return m_gpu->lightGuiding.stats;
  }
  remixapi_ShadowStatisticsEXT PathTracer::shadowStatistics() const {
    const auto &g = *m_gpu;
    auto result = g.denoiser ? g.denoiser->shadowStatistics()
                             : remixapi_ShadowStatisticsEXT{.structSize = sizeof(remixapi_ShadowStatisticsEXT)};
    result.supported = g.sigmaCapable;
    result.renderedFrames += g.shadowFrames;
    result.historyResets += g.shadowResets;
    result.sunAngularDiameterDegrees = g.previousSun[6];
    const char *reason = !result.supported ? "SIGMA is unavailable on this build/device" : g.postFailure.c_str();
    std::strncpy(result.unavailableReason, reason, sizeof(result.unavailableReason) - 1);
    return result;
  }
  bool PathTracer::translucencyDenoiserActive() const { return m_gpu->denoiser && m_gpu->denoiser->foregroundActive(); }
  remixapi_DenoisingStatisticsEXT PathTracer::denoisingStatistics() const {
    auto &g = *m_gpu;
    auto result = g.denoiser ? g.denoiser->statistics()
                             : remixapi_DenoisingStatisticsEXT{.structSize = sizeof(remixapi_DenoisingStatisticsEXT)};
    result.historyResets += g.historyResets;
    result.renderedFrames += g.denoisedFrames;
    result.peakMemoryBytes = std::max(result.peakMemoryBytes, g.postPeakMemory);
    std::strncpy(result.unavailableReason, g.postFailure.c_str(), sizeof(result.unavailableReason) - 1);
    return result;
  }
  // The temporal lighting requests of one configuration: its opaque stage (by
  // split lighting, local lights and SIGMA), the passes every configuration
  // has, and its split direct, ReSTIR and confidence passes; each pipeline
  // lands in its target.
  std::vector<PathTracer::Gpu::LightingRequest> PathTracer::Gpu::temporalRequests(bool split, bool sigma, bool local,
                                                                                  bool restirPasses, bool reblur,
                                                                                  bool separateIndirect,
                                                                                  const TemporalTargets &t) const {
    std::vector<LightingRequest> requests;
    auto make = [&](trace::Stage stage, VkPipeline *out) {
      // The multi-sheet pass compiles in the background: the composition
      // pass composes layered pixels from the front sheet's light meanwhile.
      requests.push_back(
          {lightingStage(stage), temporalLayout, out, out == t.opaque || out == t.splitDirect || out == t.indirect,
           true, out == t.splitDirect, out != t.psr && out != t.frontGuides, separateIndirect && out == t.opaque,
           out == t.transparency, out == t.opaque || out == t.splitDirect, out == t.opaque || out == t.sheet});
    };
    // The separate indirect pass and its consumer compile together. (Its
    // single kernel: not where the wavefront kernels are the pass.)
    if (separateIndirect && !*t.indirect && !wavefrontPlanned(lightingOptions))
      make(trace::Stage::indirectTemporal, t.indirect);
    if (split && sigma)
      make(trace::Stage::splitLocalSigmaTemporal, t.opaque);
    else if (split)
      make(trace::Stage::splitLocalTemporal, t.opaque);
    else if (local && sigma)
      make(trace::Stage::localSigmaTemporal, t.opaque);
    else if (local)
      make(trace::Stage::localTemporal, t.opaque);
    else if (sigma)
      make(trace::Stage::sigmaTemporal, t.opaque);
    else
      make(trace::Stage::temporal, t.opaque);
    if (!lightingOptions.layerReuse)
      make(trace::Stage::temporalTransparency, t.transparency);
    make(trace::Stage::frontGuides, t.frontGuides);
    make(trace::Stage::psr, t.psr);
    make(trace::Stage::psrShade, t.psrShade);
    make(trace::Stage::singleTemporalTransparency, t.single);
    make(trace::Stage::sheetLightingTemporal, t.sheet);
    if (split)
      make(trace::Stage::splitLocalDirect, t.splitDirect);
    if (restirPasses) {
      requests.push_back({trace::Stage::splitRestirInitial, temporalLayout, t.restirInitial, false});
      requests.push_back({trace::Stage::splitRestirSpatial, temporalLayout, t.restirSpatial, false});
    }
    if (reblur)
      make(trace::Stage::confidence, t.confidence);
    return requests;
  }

  // The other configurations' temporal pipelines (and their split variants),
  // queued for idle compiler workers once this one's are requested: switching
  // ray reconstruction, the denoiser, SIGMA, split local lighting or ReSTIR
  // then finds them compiled (or compiling, promoted when requested). Their
  // keys match because the denoiser's input layout no longer follows the
  // configuration. Only this SHARC choice, separate indirect role and shadow
  // early-out are covered; changing those compiles on demand.
  void PathTracer::Gpu::prewarmTemporalConfigurations(bool separateIndirect) {
    if (!lightingOptions.precompileConfigurations)
      return;
    VkPipeline scratch[12] = {};
    const TemporalTargets targets{&scratch[0], &scratch[1], &scratch[2], &scratch[3], &scratch[4],  &scratch[5],
                                  &scratch[6], &scratch[7], &scratch[8], &scratch[9], &scratch[10], &scratch[11]};
    std::vector<LightingRequest> requests;
    const bool allowSplit = lightingOptions.emissiveLights || lightingOptions.restir;
    const bool allowRestir = lightingOptions.restir;
    const bool kinds[][3] = {{true, true, true},   {true, false, true},  {false, true, true},
                             {false, false, true}, {false, true, false}, {false, false, false}};
    for (const auto &[split, sigma, local] : kinds) {
      if (split && !allowSplit)
        continue;
      for (auto &request : temporalRequests(split, sigma, local, split && allowRestir,
                                            postCapabilities.reblurShSupported, separateIndirect, targets))
        if (std::none_of(requests.begin(), requests.end(),
                         [&](const LightingRequest &r) { return r.stage == request.stage; }))
          requests.push_back(request);
    }
    prewarmingLighting = true;
    struct Reset {
      bool &flag;
      ~Reset() { flag = false; }
    } reset{prewarmingLighting};
    createLightingPipelines(requests);
  }
} // namespace remix
