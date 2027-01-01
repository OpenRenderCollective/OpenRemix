/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "platform/utf8_path.h"
#include "postfx/remixfx_module.h"
#include "runtime/runtime.h"
#include "upscale/camera.h"
#include "upscale/ngx.h"

#include <cstdio>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <charconv>
#include <cmath>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace remix {
#if REMIX_HAS_USD
  // Retained BC blocks are read only by USD captures.
  constexpr bool kCaptures = true;
#else
  constexpr bool kCaptures = false;
#endif
  remixapi_ErrorCode RemixNativeRuntime::selectBackend(const char *value) {
    auto next = m_profiles.current();
    if (config::set(next, "rtx.native.backend", value) != config::SetResult::Success)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    if (next.backend == config::Backend::ForwardPlus && !m_forwardSupported)
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    if (next.backend == config::Backend::PathTrace && !m_traceSupported) {
      SDL_Log("Path tracing unavailable: %s", m_traceUnavailable.c_str());
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    }
    m_backendFailed = false;
    m_profiles.edit(next);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::configureSetting(const char *key, const char *value) {
    auto next = m_profiles.current();
    // These two hold an entry per effect or setting: a host names the ones it
    // changes, the others stay (as in Remix Plus).
    std::string merged;
    const std::string_view name(key);
    if (name == "rtx.postfx.external.effectEnabledStates")
      value = (merged = postfx::mergeRemixFxAssignments(next.effects.states, value)).c_str();
    else if (name == "rtx.postfx.external.effectParameterValues")
      value = (merged = postfx::mergeRemixFxAssignments(next.effects.values, value)).c_str();
    if (config::set(next, key, value) != config::SetResult::Success || !m_profiles.edit(next))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    // Texture creation needs no frame boundary: later CreateTexture calls see it.
    m_raster.setKeepCompressedTextures(m_profiles.current().compressedTextures);
    scene::retainCompressedUploads = kCaptures && m_profiles.current().captureRetainTextureData;
    scene::sceneUpAxis = m_profiles.current().zUp ? 2 : 1;
    m_raster.setRefreshGeometry(m_profiles.current().refreshGeometry);
    m_raster.setBlendedCutouts(m_profiles.current().blendedCutouts);
    // The host's next submission already sees it (else from the next frame).
    m_hostPasses.setEnabled(m_profiles.current().hostPasses);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::configureTracing(const char *key, const char *value) {
    if (!std::strcmp(key, "sharcReset")) {
      unsigned number = 0;
      const auto end = value + std::strlen(value);
      auto parsed = std::from_chars(value, end, number);
      if (std::strcmp(value, "true") && (parsed.ec != std::errc{} || parsed.ptr != end || number != 1))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      ++m_sharcReset;
      return REMIXAPI_ERROR_CODE_SUCCESS;
    }
    return configureSetting((std::string("rtx.native.pathtrace.") + key).c_str(), value);
  }

  remixapi_ErrorCode RemixNativeRuntime::configureDefault(const char *key, const char *value) {
    if (!m_profiles.setDefault(key, value))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    const auto &settings = m_profiles.current();
    if (settings.backend == config::Backend::PathTrace && !m_traceSupported) {
      // A path-tracing default where it cannot run: the raster backend stays.
      auto next = settings;
      next.backend = 0;
      m_profiles.edit(next);
    }
    m_raster.setKeepCompressedTextures(m_profiles.current().compressedTextures);
    scene::retainCompressedUploads = kCaptures && m_profiles.current().captureRetainTextureData;
    scene::sceneUpAxis = m_profiles.current().zUp ? 2 : 1;
    m_raster.setRefreshGeometry(m_profiles.current().refreshGeometry);
    m_raster.setBlendedCutouts(m_profiles.current().blendedCutouts);
    m_hostPasses.setEnabled(m_profiles.current().hostPasses);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  namespace {
    std::string resourceKey(const config::Settings &settings, VkExtent2D extent, bool perspective, bool local,
                            bool emissive) {
      // Only changes to resource/pipeline contracts replace the renderer.
      // Continuous lighting and display edits keep their temporal state.
      const auto &trace = settings.trace;
      const uint32_t separateLocal = normalized(trace).separateLocalLighting;
      const uint32_t fields[] = {
          settings.backend, trace.accumulate, trace.validation, trace.denoiser, trace.taa,
          trace.sigma, trace.localDenoiser, separateLocal, trace.restir, uint32_t(trace.upscaler),
          trace.dlssQuality, trace.fsrQuality, trace.xessQuality, trace.dlssRayReconstruction,
          trace.sharc, trace.sharcDebug, trace.sharcCapacityLog2, trace.bounces != 0, trace.rasterPrimary,
          extent.width, extent.height, perspective, local, emissive && separateLocal != 0};
      // A delimited integer tuple preserves the same resource distinctions
      // without serializing profile fields that cannot affect this key.
      std::string key;
      key.reserve(std::size(fields) * 11);
      for (const uint32_t field : fields) {
        char value[10];
        const auto result = std::to_chars(std::begin(value), std::end(value), field);
        key.append(value, result.ptr);
        key.push_back(':');
      }
      return key;
    }
  } // namespace
  bool RemixNativeRuntime::preparationPending() const {
    const auto pipelines = m_pipelines ? m_pipelines->statistics() : pipeline::Statistics{};
    return pipelines.completed != pipelines.requested || bool(m_preparation) || bool(m_postPreparation) ||
           m_rasterPreparing || (m_ngxPreparing && m_ngxPreparing->load()) || bool(m_forwardPreparation) ||
           (m_traceSupported && m_profiles.current().backend == config::Backend::PathTrace && !m_pathTracer &&
            !m_worldCameraHold && m_preparationFailure.empty());
  }
  void RemixNativeRuntime::retireTracer(std::unique_ptr<PathTracer> tracer, std::shared_ptr<void> depth) {
    if (!tracer)
      return;
    m_tracerUpAxis = tracer->upAxis();
    std::shared_ptr<void> sdkGuard;
    const auto backend = tracer->upscalingStatistics().backend;
    if (backend == upscale::Backend::DlssSr || backend == upscale::Backend::DlssRr) {
      auto count = m_ngxPreparing;
      ++*count;
      sdkGuard = std::shared_ptr<void>(count.get(), [count](void *) { --*count; });
    }
    auto retired = std::shared_ptr<PathTracer>(std::move(tracer));
    m_pipelines->prepare("retire-" + std::to_string(++m_preparationGeneration), [retired, depth, sdkGuard]() mutable {
      retired.reset();
      depth.reset();
      sdkGuard.reset();
    });
  }
  void RemixNativeRuntime::applySettings() {
    const auto &settings = m_profiles.current();
    m_requestedBackend = settings.backend;
    m_raster.setKeepCompressedTextures(settings.compressedTextures);
    {
      const auto &d = settings.trace.displacement;
      scene::relief::Settings relief;
      relief.enabled = d.on();
      relief.cones = d.coneMap.enable;
      relief.coarseOnly = d.coneMap.quality == 1;
      relief.maxResolution = d.coneMap.maxResolution;
      relief.nearRadius = d.coneMap.nearRadius;
      relief.raySteps = d.coneMap.rayStepsPerCandidate;
      relief.diskCache = d.coneMap.enableDiskCache;
      relief.cacheDirectory = utf8Path(d.coneMap.cachePath);
      relief.cacheMaxBytes = uint64_t(d.coneMap.cacheMaxMB) << 20;
      m_raster.setReliefSettings(relief);
      m_raster.serviceRelief();
    }
    scene::retainCompressedUploads = kCaptures && settings.captureRetainTextureData;
    scene::sceneUpAxis = settings.zUp ? 2 : 1;
    m_raster.setRefreshGeometry(settings.refreshGeometry);
    m_raster.setBlendedCutouts(settings.blendedCutouts);
    m_raster.syncHiddenTextures(settings.hideTextures);
    syncMaterialEditorOverrides();
    // Read by the frame's recording (the render thread with asynchronous presentation).
    m_gpuTimersEnabled = settings.gpuPassTimers;
    // Startup needs the requested presenter settings before there is a target.
    // Tracing settings activate in prepareSettings only after preflight
    // succeeds.
    m_vsync = settings.vsync;
    m_lowLatencyRequested = (m_lowLatencySupported || m_antiLagSupported) && !m_headless &&
                            (settings.lowLatency || settings.frameGeneration);
    // OpenXR shows rendered frames only.
    m_frameGenerationRequested = settings.frameGeneration && !m_headless && !xrActive()
                                     ? std::clamp(settings.frameGenerationFrames, 1u, FrameGeneration::maxGenerated)
                                     : 0;
    // Takes effect in prepareFrameGeneration, through a new swapchain.
    m_frameGenerationBackend = settings.frameGenerationBackend;
    if (!m_initialized || !settings.backend || !m_traceSupported) {
      if (!m_initialized)
        m_appliedSettings = settings;
      std::copy(settings.clearColor.begin(), settings.clearColor.end(), m_clearColor);
    }
  }
  void RemixNativeRuntime::configureEffects(const config::Settings &settings) {
    static const std::filesystem::path program = [] {
      std::error_code error;
#if defined(_WIN32)
      std::wstring file(32768, L'\0');
      const auto size = GetModuleFileNameW(nullptr, file.data(), DWORD(file.size()));
      file.resize(size < file.size() ? size : 0);
      return std::filesystem::path(file).parent_path();
#else
      return std::filesystem::read_symlink("/proc/self/exe", error).parent_path();
#endif
    }();
    postfx::RemixFxSettings effects{
        .enabled = settings.effects.enabled, .states = settings.effects.states, .values = settings.effects.values};
    if (!settings.effects.folder.empty())
      effects.folder = (program / utf8Path(settings.effects.folder)).lexically_normal();
    m_effects.configure(effects);
  }
  void RemixNativeRuntime::prepareSettings() {
    const auto &settings = m_profiles.current();
    configureEffects(settings);
    m_hostPasses.setEnabled(settings.hostPasses);
    m_hostPasses.setEdgeSmoothing(settings.hostPassEdges);
    const auto ngxCapabilities = m_ngx->capabilities();
    const bool needsNgx = settings.trace.upscaler != upscale::Mode::Off &&
                          settings.trace.upscaler != upscale::Mode::Fsr31 &&
                          settings.trace.upscaler != upscale::Mode::Xess && ngxCapabilities.sdk &&
                          (!ngxCapabilities.initializationComplete || ngxCapabilities.sr || ngxCapabilities.rr);
    // This frame: the API's scene, or the published frame with asynchronous
    // presentation (published before settings are prepared).
    const auto &frame = renderer();
    const bool perspective = frame.cameraValid() && upscale::supportsCamera(frame.projection());
    const bool detectedEmissive =
        frame.staticEmissiveCount() || std::any_of(frame.draws().begin(), frame.draws().end(), [](const auto &draw) {
          const auto &e = draw.material->emission;
          return draw.traced() && (e[0] > 0 || e[1] > 0 || e[2] > 0);
        });
    // Match the tracer's sticky local-light contract: temporary culling must
    // not repeatedly rebuild denoisers or discard their histories.
    m_localSourcesSeen = settings.backend && (m_localSourcesSeen || frame.hasSphereLights() || detectedEmissive);
    // Emissive discovery can require split temporal lighting. Treat that as a
    // prepared resource contract, not an in-place render-thread pipeline change.
    m_emissiveSourcesSeen =
        settings.backend &&
        (m_emissiveSourcesSeen || (settings.trace.localLights && settings.trace.emissiveLights && detectedEmissive));
    const bool emissive = m_emissiveSourcesSeen;
    // SIGMA's sun-only composition multiplies the whole direct signal by its
    // shadow mask. Reserve a separate local signal when local lighting is
    // enabled, so a newly appearing torch is never treated as sunlight while
    // a scene-dependent optimization is being prepared.
    const bool local = m_localSourcesSeen || (settings.trace.sigma && settings.trace.localLights);
    // A menu or loading screen has no perspective camera. A renderer prepared
    // for it runs without the upscaler (NRD denoising in place of DLSS-RR)
    // and is replaced as soon as the world appears, its compiles having held
    // the workers meanwhile. Hold the first preparation for the world's
    // camera, within a bound.
    const auto now = std::chrono::steady_clock::now();
    const bool wantsWorldCamera = !m_pathTracer && !m_preparation && settings.backend == config::Backend::PathTrace &&
                                  m_traceSupported && settings.trace.upscaler != upscale::Mode::Off && !perspective;
    if (!wantsWorldCamera)
      m_worldCameraWait = {};
    else if (m_worldCameraWait == std::chrono::steady_clock::time_point{})
      m_worldCameraWait = now;
    const bool holding = wantsWorldCamera && now - m_worldCameraWait < std::chrono::seconds(120);
    // Not loading while held: the raster backend presents the menu as it is.
    m_worldCameraHold = holding;
    const auto requestedKey = resourceKey(settings, m_swapchainExtent, perspective, local, emissive);
    if (requestedKey != m_reconstructionFailureKey) {
      m_reconstructionFailureMask = 0;
      m_reconstructionFailure.clear();
      m_reconstructionFailureKey = requestedKey;
    }
    if (m_pathTracer) {
      const auto reconstruction = m_pathTracer->upscalingStatistics();
      if (reconstruction.failed &&
          requestedKey == resourceKey(m_appliedSettings, m_swapchainExtent, perspective, local, emissive)) {
        m_reconstructionFailureMask |= 1u << uint32_t(reconstruction.backend);
        m_reconstructionFailure = reconstruction.failure;
      }
    }
    const auto key = requestedKey + ":fallback:" + std::to_string(m_reconstructionFailureMask);
    // Suppress automatic retries only while the failed request remains
    // selected. Leaving it and returning is an explicit new attempt.
    if (key != m_failedPreparationKey)
      m_failedPreparationKey.clear();
    const auto revision = m_configurationRevision.request(key);
    auto retire = [&] {
      if (!m_preparation)
        return;
      m_pipelines->cancel(m_preparation->job);
      m_obsoletePreparations.push_back(std::move(m_preparation));
    };
    // A submitted NGX initialization owns GPU resources even if superseded.
    // Retire it only after its fence, on this same queue thread.
    for (auto it = m_obsoletePreparations.begin(); it != m_obsoletePreparations.end();) {
      auto &old = **it;
      if (!old.job->ready()) {
        ++it;
        continue;
      }
      if (old.tracer && !old.tracer->finishPreparation(m_queue)) {
        ++it;
        continue;
      }
      retireTracer(std::move(old.tracer), old.depth);
      it = m_obsoletePreparations.erase(it);
    }
    if (prepareForwardSettings()) {
      retire();
      if (m_pathTracer) {
        const auto status = vkDeviceWaitIdle(m_device);
        if (status != VK_SUCCESS)
          throw status;
        retireTracer(std::move(m_pathTracer), renderer().depthLifetime());
      }
      m_activePreparationKey.clear();
      m_traceOptions = normalized(settings.trace);
      preparePostProcessing();
      return;
    }
    if (!settings.backend || !m_traceSupported) {
      retire();
      if (m_pathTracer) {
        const auto status = vkDeviceWaitIdle(m_device);
        if (status != VK_SUCCESS)
          throw status;
        retireTracer(std::move(m_pathTracer), renderer().depthLifetime());
      }
      m_activePreparationKey.clear();
      m_backend = m_targetBackend = 0;
      m_appliedSettings = settings;
    } else {
      if (m_preparation && m_preparation->key != key)
        retire();
      if (key != m_activePreparationKey && key != m_failedPreparationKey && !m_preparation && !holding) {
        auto next = std::make_shared<PreparedConfiguration>();
        next->key = key;
        next->generation = ++m_preparationGeneration;
        next->revision = revision;
        next->depth = renderer().depthLifetime();
        const auto physical = m_physicalDevice;
        const auto device = m_device;
        const auto family = m_queueFamily;
        const bool micromaps = m_opacityMicromaps;
        const bool softwareRays = m_softwareRayQuery;
        const auto pass = m_renderPass;
        const auto extent = m_swapchainExtent;
        const auto depthFormat = renderer().depthFormat();
        const auto depth = renderer().depthView();
        const auto options = normalized(settings.trace);
        const auto ngx = m_ngx;
        const auto exposureState = m_exposureState;
        const auto failedBackends = m_reconstructionFailureMask;
        const auto reconstructionFailure = m_reconstructionFailure;
        // Increment on the render thread before enqueuing so no evaluation can
        // race the beginning of a worker's SDK initialization call.
        std::shared_ptr<void> sdkGuard;
        if (needsNgx) {
          auto count = m_ngxPreparing;
          ++*count;
          sdkGuard = std::shared_ptr<void>(count.get(), [count](void *) { --*count; });
        }
        next->job = m_pipelines->prepare(std::to_string(next->generation), [=] {
          if (sdkGuard)
            ngx->initializeDevice();
          auto tracer = std::make_unique<PathTracer>();
          tracer->initialize(physical, device, family, true, options.rasterPrimary, exposureState, micromaps,
                             softwareRays);
          tracer->setNgx(ngx);
          tracer->configureTarget(pass, extent, depthFormat, depth);
          tracer->prepareConfiguration(options, perspective, local, emissive, failedBackends, reconstructionFailure);
          next->tracer = std::move(tracer);
          (void)sdkGuard;
        });
        m_pipelines->note("renderer preparation " + std::to_string(next->generation) + " started");
        m_preparation = std::move(next);
        m_preparationFailure.clear();
      }
      if (m_preparation && m_configurationRevision.accepts(m_preparation->revision) && m_preparation->job->ready()) {
        try {
          m_preparation->job->check();
          if (m_preparation->tracer->finishPreparation(m_queue)) {
            // Raster sky/overlay states are also required by the replacement.
            // Discover them before activation while the old renderer is usable.
            renderer().setSkyTarget(m_preparation->tracer->skyPass());
            const bool rasterReady = renderer().preparePipelines(true);
            renderer().setSkyTarget(m_pathTracer ? m_pathTracer->skyPass() : VK_NULL_HANDLE);
            if (!rasterReady)
              return;
            const auto status = vkDeviceWaitIdle(m_device);
            if (status != VK_SUCCESS)
              throw status;
            retireTracer(std::move(m_pathTracer), renderer().depthLifetime());
            m_pathTracer = std::move(m_preparation->tracer);
            m_pathTracer->setUpAxis(m_tracerUpAxis);
            m_exposureState = m_pathTracer->exposureState();
            m_activePreparationKey = m_preparation->key;
            const auto statistics = m_pipelines->statistics();
            SDL_Log("OpenRemix preparation: generation=%llu elapsed_ms=%.3f "
                    "created=%llu reused=%llu cache_hits=%llu",
                    (unsigned long long)m_preparation->generation,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_preparation->started)
                        .count(),
                    (unsigned long long)statistics.created, (unsigned long long)statistics.reused,
                    (unsigned long long)statistics.cacheHits);
            char event[160];
            std::snprintf(
                event, sizeof(event), "renderer preparation %llu active after %.0f ms",
                (unsigned long long)m_preparation->generation,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_preparation->started)
                    .count());
            m_pipelines->note(event);
            m_preparation.reset();
            m_backend = m_targetBackend = 1;
            m_traceUnavailable.clear();
          }
        } catch (VkResult result) {
          if (result == VK_ERROR_DEVICE_LOST)
            throw;
          m_preparationFailure = "Configuration preparation failed (Vulkan " + std::to_string(result) + ")";
        } catch (const std::exception &error) {
          m_preparationFailure = error.what();
        } catch (...) {
          m_preparationFailure = "Configuration preparation failed";
        }
        if (!m_preparationFailure.empty()) {
          m_traceUnavailable = m_preparationFailure;
          m_failedPreparationKey = key;
          retire();
          SDL_Log("%s", m_preparationFailure.c_str());
        }
      }
      if (key == m_activePreparationKey) {
        m_appliedSettings = settings;
        m_preparationFailure.clear();
      }
    }
    m_traceOptions = normalized(m_appliedSettings.trace);
    m_traceOptions.sharcReset = m_sharcReset;
    preparePostProcessing();
    std::copy(m_appliedSettings.clearColor.begin(), m_appliedSettings.clearColor.end(), m_clearColor);
    m_loading = (m_preparation && needsNgx) ||
                (settings.backend == config::Backend::PathTrace && m_traceSupported && !m_pathTracer && !holding) ||
                m_ngxPreparing->load() != 0;
  }

  upscale::Statistics RemixNativeRuntime::reconstructionStatistics() const {
    const auto *busy = busyState();
    auto result = busy ? busy->upscaling : m_pathTracer ? m_pathTracer->upscalingStatistics() : upscale::Statistics{};
    result.requested = m_profiles.current().trace.upscaler;
    if (m_ngx) {
      const auto caps = m_ngx->capabilities();
      result.srSupported = caps.sr;
      result.rrSupported = caps.rr;
      result.sdkAvailable = caps.sdk;
      if (result.failure.empty() && !result.active)
        result.failure = caps.reason;
    }
    return result;
  }
  config::SkyState RemixNativeRuntime::skyState() const {
    return m_pathTracer ? m_pathTracer->skyState() : config::SkyState{};
  }

  remixapi_BackendCapabilitiesEXT RemixNativeRuntime::backendCapabilities() const {
    remixapi_BackendCapabilitiesEXT result = {.structSize = sizeof(result),
                                              .supportedBackends =
                                                  1u | (m_traceSupported ? 2u : 0u) | (m_forwardSupported ? 4u : 0u),
                                              .activeBackend = m_backend,
                                              .requestedBackend = m_profiles.current().backend};
    const auto &reason =
        m_profiles.current().backend == config::Backend::ForwardPlus ? m_forwardFailure : m_traceUnavailable;
    std::strncpy(result.unavailableReason, reason.c_str(), sizeof(result.unavailableReason) - 1);
    return result;
  }

  remixapi_TracingStatisticsEXT RemixNativeRuntime::tracingStatistics() const {
    const auto *busy = busyState();
    auto result = busy           ? busy->tracing
                  : m_pathTracer ? m_pathTracer->statistics()
                                 : remixapi_TracingStatisticsEXT{.structSize = sizeof(remixapi_TracingStatisticsEXT)};
    result.redrawRequested = preparationPending() || (m_backend && postProcessingStatistics().adapting) ||
                             (m_backend && (result.redrawRequested || m_profiles.current().trace.accumulate)) ||
                             m_backend != m_targetBackend || m_profiles.current() != m_appliedSettings;
    return result;
  }
  remixapi_SharcStatisticsEXT RemixNativeRuntime::sharcStatistics() const {
    const auto *busy = busyState();
    auto result = busy           ? busy->sharc
                  : m_pathTracer ? m_pathTracer->sharcStatistics()
                                 : remixapi_SharcStatisticsEXT{.structSize = sizeof(remixapi_SharcStatisticsEXT)};
    result.requested = m_profiles.current().trace.sharc;
    if (!m_pathTracer)
      std::strncpy(result.unavailableReason,
                   REMIX_HAS_SHARC ? "Path tracing is inactive" : "SHARC was disabled at build time",
                   sizeof(result.unavailableReason) - 1);
    return result;
  }
  remixapi_LocalLightGuidingStatisticsEXT RemixNativeRuntime::localLightGuidingStatistics() const {
    const auto *busy = busyState();
    auto result =
        busy ? busy->guiding
        : m_pathTracer
            ? m_pathTracer->localLightGuidingStatistics()
            : remixapi_LocalLightGuidingStatisticsEXT{.structSize = sizeof(remixapi_LocalLightGuidingStatisticsEXT)};
    result.requested = m_profiles.current().trace.localGuiding;
    result.influenceRange = m_profiles.current().trace.localRange;
    return result;
  }
  remixapi_LocalLightSetStatisticsEXT RemixNativeRuntime::localLightSetStatistics() const {
    const auto *busy = busyState();
    return busy ? busy->localLightSet
           : m_pathTracer
               ? m_pathTracer->localLightSetStatistics()
               : remixapi_LocalLightSetStatisticsEXT{.structSize = sizeof(remixapi_LocalLightSetStatisticsEXT)};
  }
  remixapi_CameraCullingStatisticsEXT RemixNativeRuntime::cameraCullingStatistics() const {
    const auto *busy = busyState();
    return busy ? busy->cameraCulling
           : m_pathTracer
               ? m_pathTracer->cameraCullingStatistics()
               : remixapi_CameraCullingStatisticsEXT{.structSize = sizeof(remixapi_CameraCullingStatisticsEXT)};
  }
  remixapi_LocalLightStatisticsEXT RemixNativeRuntime::localLightStatistics() const {
    const auto *busy = busyState();
    auto result = busy ? busy->localLight
                  : m_pathTracer
                      ? m_pathTracer->localLightStatistics()
                      : remixapi_LocalLightStatisticsEXT{.structSize = sizeof(remixapi_LocalLightStatisticsEXT)};
    result.enabled = m_profiles.current().trace.localLights;
    result.samples = m_profiles.current().trace.localSamples;
    return result;
  }
  remixapi_ShadowStatisticsEXT RemixNativeRuntime::shadowStatistics() const {
    const auto *busy = busyState();
    auto result = busy           ? busy->shadow
                  : m_pathTracer ? m_pathTracer->shadowStatistics()
                                 : remixapi_ShadowStatisticsEXT{.structSize = sizeof(remixapi_ShadowStatisticsEXT)};
    result.requested = m_profiles.current().trace.sigma;
    return result;
  }
  remixapi_DenoisingStatisticsEXT RemixNativeRuntime::denoisingStatistics() const {
    const auto *busy = busyState();
    auto result = busy ? busy->denoising
                  : m_pathTracer
                      ? m_pathTracer->denoisingStatistics()
                      : remixapi_DenoisingStatisticsEXT{.structSize = sizeof(remixapi_DenoisingStatisticsEXT)};
    result.requestedDenoiser = m_profiles.current().trace.denoiser;
    result.requestedTaa = m_profiles.current().trace.taa;
    if (!m_pathTracer && ((m_profiles.current().trace.denoiser && !m_denoiseCapabilities.reblurShSupported) ||
                          (m_profiles.current().trace.taa && !m_denoiseCapabilities.taaSupported)))
      std::strncpy(result.unavailableReason, m_denoiseCapabilities.unavailableReason,
                   sizeof(result.unavailableReason) - 1);
    return result;
  }
  remixapi_ErrorCode RemixNativeRuntime::vramStatistics(remixapi_VramStats &stats) const {
    stats = {};
    if (!m_initialized)
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    if (!m_profiles.current().vramStatistics)
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    // OpenRemix has no central allocator: report the resources that own
    // device memory directly. Pipeline, descriptor, swapchain and upscaler
    // allocations are not itemized; the driver figures below include them.
    // While the render thread works on a frame: the last completed frame's.
    const auto *busy = busyState();
    const auto raster = busy ? busy->memory : renderer().memoryStatistics();
    stats.usedMaterialTextureBytes = raster.textureBytes;
    stats.forkTextureCacheCount = raster.textureCount;
    stats.usedBufferBytes = raster.geometryBytes;
    stats.poolRetainedBytes = raster.pooledBytes;
    const auto forward = forwardStatistics();
    stats.usedBufferBytes += forward.bufferBytes;
    stats.usedRenderTargetBytes += forward.targetBytes;
    stats.usedAccelerationStructureBytes += forward.accelerationBytes;
    if (m_pathTracer) {
      stats.usedAccelerationStructureBytes =
          busy ? busy->tracing.accelerationBytes : m_pathTracer->statistics().accelerationBytes;
      stats.usedRenderTargetBytes =
          busy ? busy->denoising.memoryBytes : m_pathTracer->denoisingStatistics().memoryBytes;
    }
    stats.totalUsedBytes = stats.usedMaterialTextureBytes + stats.usedBufferBytes +
                           stats.usedAccelerationStructureBytes + stats.usedRenderTargetBytes;
    stats.totalAllocatedBytes = stats.totalUsedBytes + stats.poolRetainedBytes;
    if (m_memoryBudget) {
      // Process-wide usage and budget of device-local heaps.
      VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
      VkPhysicalDeviceMemoryProperties2 memory = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
                                                  .pNext = &budget};
      vkGetPhysicalDeviceMemoryProperties2(m_physicalDevice, &memory);
      for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i)
        if (memory.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
          stats.driverAllocatedBytes += budget.heapUsage[i];
          stats.driverBudgetBytes += budget.heapBudget[i];
        }
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  bool RemixNativeRuntime::videoMemoryShort() {
    // Read a few times a second: over 90% of what the driver says this process
    // may use (RTX Remix's textures start giving way at their own budget).
    if (!m_memoryBudget || ++m_memoryShortFrames % 30)
      return m_memoryShort;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
                                                .pNext = &budget};
    vkGetPhysicalDeviceMemoryProperties2(m_physicalDevice, &memory);
    VkDeviceSize used = 0, allowed = 0;
    for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i)
      if (memory.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        used += budget.heapUsage[i];
        allowed += budget.heapBudget[i];
      }
    m_memoryShort = allowed && used > allowed / 10 * 9;
    return m_memoryShort;
  }

  void RemixNativeRuntime::publishState() {
    // Render thread idle: the last completed frame's values, for the getters
    // while the frame about to be handed over renders.
    auto &s = m_published;
    s.forward = forwardStatistics();
    s.performance = m_framePerformance;
    s.breakdown = m_frameBreakdown;
    s.presentations = m_presentationCount;
    s.frameStarted = m_frameStarted;
    s.digest = (m_pathTracer ? m_pathTracer->frameDigest() : 0) * 31 + renderer().profile().digest;
    s.upscaling = m_pathTracer ? m_pathTracer->upscalingStatistics() : upscale::Statistics{};
    s.post = m_forward          ? m_forward->statistics().postProcessing
             : m_postProcessing ? m_postProcessing->statistics()
                                : postfx::Statistics{};
    if (m_pathTracer) {
      s.tracing = m_pathTracer->statistics();
      s.sharc = m_pathTracer->sharcStatistics();
      s.shadow = m_pathTracer->shadowStatistics();
      s.localLight = m_pathTracer->localLightStatistics();
      s.localLightSet = m_pathTracer->localLightSetStatistics();
      s.cameraCulling = m_pathTracer->cameraCullingStatistics();
      s.guiding = m_pathTracer->localLightGuidingStatistics();
      s.denoising = m_pathTracer->denoisingStatistics();
    } else {
      s.tracing = {.structSize = sizeof(remixapi_TracingStatisticsEXT)};
      s.sharc = {.structSize = sizeof(remixapi_SharcStatisticsEXT)};
      s.shadow = {.structSize = sizeof(remixapi_ShadowStatisticsEXT)};
      s.localLight = {.structSize = sizeof(remixapi_LocalLightStatisticsEXT)};
      s.localLightSet = {.structSize = sizeof(remixapi_LocalLightSetStatisticsEXT)};
      s.cameraCulling = {.structSize = sizeof(remixapi_CameraCullingStatisticsEXT)};
      s.guiding = {.structSize = sizeof(remixapi_LocalLightGuidingStatisticsEXT)};
      s.denoising = {.structSize = sizeof(remixapi_DenoisingStatisticsEXT)};
    }
    // Taken by the render thread after its frame (a walk of every cached
    // texture and mesh), while GetVramStats answers.
    s.memory = m_profiles.current().vramStatistics ? m_renderedMemory : RasterRenderer::MemoryStatistics{};
    s.gpuTimings = m_gpuTimers.latest();
  }

  remixapi_FeatureAvailability RemixNativeRuntime::getFeatureAvailability() const {
    remixapi_FeatureAvailability result{};
#ifdef REMIX_HAS_NRD
    result.compiledFeatures = REMIXAPI_FEATURE_NRD_BIT;
    if (m_denoiseCapabilities.reblurShSupported)
      result.availableFeatures = REMIXAPI_FEATURE_NRD_BIT;
#endif
    return result;
  }
} // namespace remix
