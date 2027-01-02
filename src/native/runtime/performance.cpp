// What the runtime tells the performance log (platform/perf_log.h): the
// device and settings at the start, and with every Present its costs and the
// work that was done for them.
#include "pathtrace/block_costs.h"
#include "pathtrace/volume_policy.h"
#include "platform/perf_log.h"
#include "platform/perf_row.h"
#include "runtime/runtime.h"
#include <cstdio>

namespace remix {
  namespace {
    void copy(char (&out)[24], std::string_view text) {
      const size_t size = std::min(text.size(), sizeof(out) - 1);
      std::copy_n(text.data(), size, out);
      out[size] = 0;
    }
  } // namespace

  // With every Present: off, on and its level as the settings say now.
  void RemixNativeRuntime::updatePerformanceLog(bool restart) {
    const uint32_t wanted = m_profiles.current().performanceLog;
    if (!m_initialized || (wanted == m_performanceLog && !restart))
      return;
    m_performanceLog = wanted; // also when it cannot be started: said once
    auto &log = perf::log();
    if (!wanted)
      return log.stop();
    if (log.running()) {
      log.setLevel(perf::Level(wanted));
      return;
    }
    if (!log.start(config::Profiles::defaultDirectory() / "performance.log", perf::Level(wanted))) {
      SDL_Log("OpenRemix: no performance log, its file cannot be written");
      return;
    }
    m_performanceCalls = m_performanceFrames = 0;
    m_loggedInactive.clear();
    m_loggedSettings.reset();
    std::string driver = std::to_string(m_properties.driverVersion);
    if (m_instanceApiVersion >= VK_API_VERSION_1_2 && m_properties.apiVersion >= VK_API_VERSION_1_2) {
      VkPhysicalDeviceDriverProperties names{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &names};
      vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
      driver = std::string(names.driverName) + " " + names.driverInfo;
    }
    const auto device = uiDevice();
    const auto memory = videoMemory();
    const bool stamps = m_frameStamps.measures();
    log.push(
        perf::Note{perf::Row("Device")
                       .text("card", device.name)
                       .count("vendor", m_properties.vendorID)
                       .text("driver", driver)
                       .text("api", device.api)
                       .yes("cardTimes", stamps)
                       .number("nanosecondsPerTick", perf::knownIf(stamps, m_properties.limits.timestampPeriod), 3)
                       .number("memoryAllowedMiB", perf::knownIf(memory.allowed != 0, memory.allowed / 1048576.), 0)
                       .text("rayQueries", m_rayQueries ? "on the card" : "in software")
                       .yes("passMarkers", m_gpuTimers.markersSupported())
                       .count("framesInFlight", m_frameCount),
                   perf::Note::Head});
    log.push(perf::Note{perf::Row("System")
                            .text("system", SDL_GetPlatform())
                            .count("processorThreads", uint64_t(SDL_GetNumLogicalCPUCores()))
                            .count("memoryMiB", uint64_t(SDL_GetSystemRAM()))
                            .yes("ownPresentation", !m_headless),
                        perf::Note::Head});
  }

  perf::Work RemixNativeRuntime::frameWork() const {
    perf::Work work;
    const auto &settings = m_profiles.current();
    work.vsync = m_presenterVsync;
    work.lowLatency = latencyActive();
    work.generated = m_frameGenerationReady ? m_generateCount : 0;
    work.outputWidth = work.renderWidth = m_swapchainExtent.width;
    work.outputHeight = work.renderHeight = m_swapchainExtent.height;
    const auto breakdown = frameBreakdown();
    if (m_backend != config::Backend::PathTrace || !m_pathTracer) {
      work.renderer = m_backend == config::Backend::ForwardPlus ? "Forward+" : "raster";
      work.unit = "draws";
      work.instances = breakdown.rasterDraws;
      return work;
    }
    work.renderer = "ray traced";
    work.unit = "instances";
    work.instances = breakdown.traceInstances;
    const auto upscaling = reconstructionStatistics();
    if (upscaling.active) {
      work.renderWidth = upscaling.render.width;
      work.renderHeight = upscaling.render.height;
      work.upscaler = upscale::name(upscaling.backend);
      copy(work.mode,
           config::read(settings, upscaling.backend == upscale::Backend::Fsr31  ? "rtx.native.pathtrace.fsrQuality"
                                  : upscaling.backend == upscale::Backend::Xess ? "rtx.native.pathtrace.xessQuality"
                                                                                : "rtx.native.pathtrace.dlssQuality"));
    }
    if (const auto cache = sharcStatistics(); cache.active && cache.queryAttempts) {
      work.cacheHits = double(cache.queryHits) / cache.queryAttempts;
      work.cacheEntries = cache.occupiedEntries;
    }
    work.bounces = tracingStatistics().indirectBounces;
    const auto lights = localLightStatistics();
    work.lights = lights.lightCount;
    work.activeLights = lights.activeLights;
    return work;
  }

  // What the settings ask for and this frame did not get, with the reason.
  std::string RemixNativeRuntime::inactiveSettings() const {
    std::string text;
    const auto add = [&](const char *what, std::string_view reason) {
      text += (text.empty() ? "" : "; ") + std::string(what) + " (" +
              std::string(reason.empty() ? "no reason given" : reason) + ")";
    };
    const auto &settings = m_profiles.current();
    const bool preparing = preparationPending();
    if (m_backend != settings.backend) {
      const auto capabilities = backendCapabilities();
      add(settings.backend == config::Backend::PathTrace     ? "path tracing"
          : settings.backend == config::Backend::ForwardPlus ? "Forward+"
                                                             : "raster",
          capabilities.unavailableReason[0] ? capabilities.unavailableReason
          : !m_preparationFailure.empty()   ? m_preparationFailure.c_str()
          : preparing                       ? "its shaders are still being compiled"
                                            : "");
    }
    if (m_pathTracer && m_backend == config::Backend::PathTrace) {
      if (!m_preparationFailure.empty())
        add("the newest path tracer settings", m_preparationFailure);
      const auto upscaling = reconstructionStatistics();
      if (settings.trace.upscaler != upscale::Mode::Off && !upscaling.active)
        add("upscaler", upscaling.failure);
      else if (settings.trace.upscaler == upscale::Mode::Dlss && settings.trace.dlssRayReconstruction &&
               upscaling.backend != upscale::Backend::DlssRr)
        add("DLSS Ray Reconstruction", upscaling.failure);
      if (!upscaling.rrNote.empty())
        add("the Ray Reconstruction model", upscaling.rrNote);
      if (const auto sparse = trace::g_sparseState; sparse.requested && !sparse.launched)
        add("sparse rendering", sparse.reason);
      if (const auto tiles = trace::g_sheetTileState; tiles.requested && !tiles.active)
        add("sheet tiles", tiles.reason);
      if (const auto volume = trace::g_volumeState; volume.requested && !volume.active)
        add("volumetrics", volume.reason);
      if (const auto cache = sharcStatistics(); cache.requested && !cache.active)
        add("the light cache", cache.unavailableReason);
      if (const auto lights = localLightStatistics(); lights.enabled && lights.unavailableReason[0])
        add("local lights", lights.unavailableReason);
      if (settings.trace.opacityMicromaps && !m_opacityMicromaps)
        add("opacity micromaps", "the card or its driver lacks VK_EXT_opacity_micromap");
    }
    if (settings.sky.enabled && !m_skyUnavailable.empty())
      add("the sky", "the card lacks " + m_skyUnavailable);
    if (settings.frameGeneration && !m_frameGenerationReady)
      add("frame generation", m_frameGenerationStatus);
    if (settings.lowLatency && !latencyActive())
      add("low latency", !m_lowLatencySupported && !m_antiLagSupported ? "the card or its driver has no such mode"
                         : !latencyWanted()                            ? "only with path tracing or frame generation"
                                                                       : "");
    if (settings.hdr && !m_hdrOutput.active())
      add("HDR", m_hdrStatus);
    if (!m_postFailure.empty())
      add("post-processing", m_postFailure);
    if (m_pipelines)
      if (const auto pipelines = m_pipelines->statistics(); pipelines.failed)
        add("shaders", std::to_string(pipelines.failed) + " failed to compile, pipelines.request names them");
    if (preparing)
      add("prepared shaders", "still compiling, some passes may be missing");
    return text;
  }

  // Under the API mutex, with the host's last complete frame.
  void RemixNativeRuntime::logPerformance(const perf::HostFrame &host) {
    auto &log = perf::log();
    if (!log.running())
      return;
    // The statistics are copied structures: a few times a second is enough.
    // The share of lit pixels can change with every frame.
    if (m_performanceCalls % 16 == 0) {
      const auto memory = videoMemory();
      m_performanceWork = frameWork();
      m_performanceMemory = {memory.used, memory.allowed};
    }
    m_performanceWork.lit = m_litShare;
    if (m_performanceCalls++ % 64 == 0) {
      if (auto changed = config::changedSettings(m_profiles.current()); changed != m_loggedSettings) {
        m_loggedSettings = changed;
        log.push(perf::Settings{std::move(changed)});
      }
      if (auto inactive = inactiveSettings(); inactive != m_loggedInactive) {
        m_loggedInactive = std::move(inactive);
        log.push(perf::Note{m_loggedInactive, perf::Note::NotInEffect});
      }
    }
    log.push(perf::Frame{host, m_performanceWork, m_performanceMemory});
  }
} // namespace remix
