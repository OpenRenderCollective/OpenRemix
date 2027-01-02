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

#include "platform/failure.h"
#include "platform/memory_release.h"
#include "runtime/runtime.h"
#include "forward/bake/cache_persistence.h"
#include "forward/probes/capture_cache.h"
#include "upscale/xess.h"

#include <string>
#include <string_view>
#include <iomanip>
#include <fstream>
#include <ctime>
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>

namespace remix {
  RemixNativeRuntime::RemixNativeRuntime() {
    // Establish destruction order before this runtime can launch persistence.
    // The service itself starts no thread until a completed map is submitted.
#if REMIX_HAS_FORWARD
    forward::bake::cache::persistence();
    forward::probes::capture_cache::persistence();
    forward::probes::capture_cache::sharedPersistence();
#endif
  }
  RemixNativeRuntime::~RemixNativeRuntime() {
    // Without a Shutdown: the render thread's frame completes first.
    waitRenderThread();
    finishDeferredPresent();
    m_presenter.stop();
    if (m_asyncActive)
      switchPresentation(false);
    m_renderThread.stop();
#if REMIX_HAS_FORWARD
    forward::bake::cache::persistence().stop();
    forward::probes::capture_cache::persistence().stop();
    forward::probes::capture_cache::sharedPersistence().stop();
#endif
    if (m_device && !m_deviceLost) {
      vkDeviceWaitIdle(m_device);
    }
    m_latencySleeper.shutdown(); // before the device and the swapchain it sleeps on go
    destroyVulkan();
    m_window.shutdown();
  }

  remixapi_ErrorCode RemixNativeRuntime::initialize(const remixapi_StartupInfo &info) {
    if (isInitialized()) {
      return REMIXAPI_ERROR_CODE_ALREADY_EXISTS;
    }
#if defined(_WIN32)
    if (info.forceNoVkSwapchain) {
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    }
#endif
    m_headless = m_disableProfiles = m_disableMods = false;
    SDL_Window *hostWindow = nullptr;
    struct Extension {
      remixapi_StructType type;
      const void *next;
    };
    for (auto p = static_cast<const Extension *>(info.pNext); p; p = static_cast<const Extension *>(p->next)) {
      if (p->type == REMIXAPI_STRUCT_TYPE_EDITOR_HOST_WINDOW_EXT) {
        hostWindow = static_cast<SDL_Window *>(reinterpret_cast<const remixapi_EditorHostWindowEXT *>(p)->sdlWindow);
        continue;
      }
      if (p->type != REMIXAPI_STRUCT_TYPE_EDITOR_STARTUP_EXT)
        continue;
      const auto &editor = *reinterpret_cast<const remixapi_EditorStartupEXT *>(p);
      if (editor.version != 1)
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      m_headless = editor.headless;
      m_disableProfiles = editor.disableProfiles;
      m_disableMods = editor.disableMods;
    }
#if !defined(__linux__) && !defined(_WIN32)
    if (m_headless)
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#endif
    m_failed = false;
    m_deviceLost = false;
    m_presentationCount = 0;
    m_lastPresentation = {};
    m_longestPresentationGap = 0;
    m_framePerformance = {.structSize = sizeof(remixapi_FramePerformanceEXT)};
    m_frameIndex = 0;
    const char *frames = std::getenv("REMIX_FRAMES_IN_FLIGHT");
    m_frameCount = frames && std::strcmp(frames, "1") == 0 ? 1u : gpuFrameCount;
    // info.disableSrgbConversionForOutput is accepted but ignored: the output
    // is always gamma 2.2 encoded (UNORM swapchain).
    const char *step = "the window"; // named in the log when startup fails there
    try {
      if (!m_disableProfiles)
        m_profiles.startup();
      m_profileUi = {};
      m_uiState = REMIXAPI_UI_STATE_NONE;
      if (!m_profiles.message().empty())
        SDL_Log("OpenRemix profiles: %s", m_profiles.message().c_str());
      // Headless with a host window: the UI runs on the host's window.
      auto status = !m_headless ? m_window.initialize(info)
                    : hostWindow ? m_window.adopt(hostWindow)
                                 : REMIXAPI_ERROR_CODE_SUCCESS;
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        SDL_Log("OpenRemix startup failed at %s (%d)", step, static_cast<int>(status));
        return status;
      }
      auto finish = [&](remixapi_ErrorCode error) {
        if (error != REMIXAPI_ERROR_CODE_SUCCESS) {
          SDL_Log("OpenRemix startup failed at %s (%d)", step, static_cast<int>(error));
          shutdown();
        }
        return error;
      };
      // OpenXR (rtx.native.xr.enable, REMIX_XR=1): its instance comes first;
      // the XR runtime then makes the Vulkan instance and device.
      {
        const bool xrWanted = !m_headless && (m_profiles.current().xr.enable || xr::environmentSwitch());
        m_xr.reset();
        if (xrWanted) {
          m_xr = std::make_unique<xr::Session>();
          if (!m_xr->createInstance("OpenRemix"))
            m_xr.reset();
        }
      }
      step = "the Vulkan instance";
      status = createInstance();
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      step = "the window's surface";
      status = m_headless ? REMIXAPI_ERROR_CODE_SUCCESS : m_window.createVulkanSurface(m_instance, nullptr, m_surface);
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      step = "choosing the device";
      QueueSelection selection;
      status = selectPhysicalDevice(selection);
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      step = "the Vulkan device";
      status = createDevice(selection);
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      if (m_xr && !m_xr->createSession(m_instance, m_physicalDevice, m_device, m_queueFamily,
                                       m_profiles.current().xr.renderScale)) {
        m_xr->destroy();
        m_xr.reset();
      }
      m_xrDriverSeen = false;
      m_xrUnitsPerMeter = 0;
      step = "the settings";
      applySettings();
      step = "the raster renderer";
      m_raster.initializeGpu(m_physicalDevice, m_device, m_textureCompression, m_memoryBudget);
      step = "the frame resources";
      status = createFrameResources();
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      step = "the UI";
      if ((!m_headless || hostWindow) && !initializeUi()) {
        return finish(REMIXAPI_ERROR_CODE_GENERAL_FAILURE);
      }
      step = "the swapchain";
      status = m_headless ? REMIXAPI_ERROR_CODE_SUCCESS : recreateSwapchain();
      if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        return finish(status);
      }
      m_initialized = true;
      return REMIXAPI_ERROR_CODE_SUCCESS;
    } catch (VkResult result) {
      SDL_Log("OpenRemix startup failed at %s: Vulkan error %d", step, static_cast<int>(result));
      shutdown();
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    } catch (const std::exception &error) {
      SDL_Log("OpenRemix startup failed at %s: %s", step, error.what());
      shutdown();
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    } catch (...) {
      SDL_Log("OpenRemix startup failed at %s", step);
      shutdown();
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
  }

  remixapi_ErrorCode RemixNativeRuntime::shutdown() {
    if (m_window.handle() && m_window.checkThread() == REMIXAPI_ERROR_CODE_WRONG_THREAD) {
      return REMIXAPI_ERROR_CODE_WRONG_THREAD;
    }
    // Asynchronous presentation: the render thread finishes its frame, its GPU
    // state returns to the API's renderer and the thread is joined before
    // anything it uses is released.
    waitRenderThread();
    finishDeferredPresent();
    m_presenter.stop();
    if (m_asyncActive)
      switchPresentation(false);
    m_renderThread.stop();
    destroyPhysics();
    // Join CPU-only persistence during explicit Shutdown, before DLL unload.
#if REMIX_HAS_FORWARD
    forward::bake::cache::persistence().stop();
    forward::probes::capture_cache::persistence().stop();
    forward::probes::capture_cache::sharedPersistence().stop();
#endif
    m_frameScene.reset();
    m_asyncCaller = m_previousAsyncCaller = m_asyncRender = {};
    m_renderedMemory = {};
    if (m_device && !m_deviceLost) {
      vkDeviceWaitIdle(m_device);
    }
    m_latencySleeper.shutdown(); // before the device and the swapchain it sleeps on go
    destroyVulkan();
    m_window.shutdown();
    m_initialized = false;
    m_frameStarted = false;
    m_failed = false;
    m_deviceLost = false;
    m_recreateSurface = false;
    m_rebuild = false;
    m_vsync = false;
    m_backend = m_requestedBackend = 0;
    m_traceOptions = {};
    if (!m_disableProfiles)
      m_profiles.savePanel(m_profiles.panel());
    m_profiles = {};
    m_appliedSettings = {};
    m_profileUi = {};
    m_backendFailed = false;
    m_targetBackend = 0;
    m_sharcReset = 0;
    const auto defaults = config::Settings{};
    std::copy(defaults.clearColor.begin(), defaults.clearColor.end(), m_clearColor);
    m_input[0] = 0;
    m_traceSupported = false;
    m_softwareRayQuery = m_rayQueries = false;
    m_denoiseCapabilities = {.structSize = sizeof(remixapi_DenoisingCapabilitiesEXT)};
    m_uiState = REMIXAPI_UI_STATE_NONE;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  void RemixNativeRuntime::noteFailure(const char *what) {
    // Rendering ends here, and a host seldom shows what SDL logs: a line in the
    // configuration folder too.
    SDL_Log("OpenRemix stopped rendering: %s", what);
    const auto path = config::Profiles::defaultDirectory() / "failure.txt";
    if (std::ofstream file{path, std::ios::app}) {
      const std::time_t now = std::time(nullptr);
      file << std::put_time(std::localtime(&now), "%F %T") << "  frame " << m_presentationCount << ": " << what << '\n';
    }
  }

  remixapi_ErrorCode RemixNativeRuntime::fail(VkResult result) {
    m_failed = true;
    const bool firstLoss = result == VK_ERROR_DEVICE_LOST && !m_deviceLost;
    m_deviceLost |= result == VK_ERROR_DEVICE_LOST;
    std::string what = "Vulkan " + std::to_string(int(result));
    if (auto &from = platform::lastFailure(); from.known) {
      const std::string_view file = from.where.file_name();
      what += " at " + std::string(file.substr(file.find_last_of("/\\") + 1)) + ":" + std::to_string(from.where.line()) +
              " (" + from.where.function_name() + ")";
      if (from.limit)
        what += ": " + std::to_string(from.count) + " of at most " + std::to_string(from.limit);
      from = {};
    }
    noteFailure(what.c_str());
    if (firstLoss && m_deviceFault && m_device) {
      // The driver's account of the loss, once.
      const auto query =
          reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(vkGetDeviceProcAddr(m_device, "vkGetDeviceFaultInfoEXT"));
      VkDeviceFaultCountsEXT counts = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
      if (query && query(m_device, &counts, nullptr) >= VK_SUCCESS) {
        counts.vendorBinarySize = 0;
        std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
        VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT,
                                     .pAddressInfos = addresses.data(),
                                     .pVendorInfos = vendors.data()};
        if (query(m_device, &counts, &info) >= VK_SUCCESS) {
          SDL_Log("Remix device fault: %s (%u addresses, %u vendor records)", info.description,
                  counts.addressInfoCount, counts.vendorInfoCount);
          for (uint32_t i = 0; i < counts.addressInfoCount; ++i)
            SDL_Log("Remix device fault address: type %d address 0x%llx precision 0x%llx",
                    static_cast<int>(addresses[i].addressType),
                    static_cast<unsigned long long>(addresses[i].reportedAddress),
                    static_cast<unsigned long long>(addresses[i].addressPrecision));
          for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
            SDL_Log("Remix device fault vendor: %s code 0x%llx data 0x%llx", vendors[i].description,
                    static_cast<unsigned long long>(vendors[i].vendorFaultCode),
                    static_cast<unsigned long long>(vendors[i].vendorFaultData));
        }
      } else {
        SDL_Log("Remix device fault: the driver gave no fault information");
      }
    }
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }

  void RemixNativeRuntime::destroyVulkan() {
    if (m_pipelines)
      m_pipelines->stop();
    if (m_pipelines) {
      const auto s = m_pipelines->statistics();
      SDL_Log("OpenRemix pipelines: created=%llu reused=%llu failed=%llu "
          "compile_ms=%.3f cache_hits=%llu "
          "driver_ns=%llu presentations=%llu longest_presentation_gap_ms=%.3f",
              (unsigned long long)s.created, (unsigned long long)s.reused, (unsigned long long)s.failed, s.milliseconds,
              (unsigned long long)s.cacheHits, (unsigned long long)s.driverNanoseconds,
          (unsigned long long)m_presentationCount, m_longestPresentationGap);
    }
    // Join before releasing staging objects, immutable layouts or the device.
    m_preparation.reset();
    m_obsoletePreparations.clear();
    m_postPreparation.reset();
    m_obsoletePost.clear();
    m_frameGenerationPreparation.reset();
    m_obsoleteFrameGeneration.clear();
    destroySwapchain();
    destroySharedFrame();
    // The XR session before the device it renders with.
    m_xrResolve.destroy();
    xrDestroyUi();
    if (m_xr)
      m_xr->destroy();
    m_xr.reset();
    m_lastFrame.reset();
    m_snapshotSupported = m_snapshotAllocationFailed = false;
    m_screenshot.reset(m_device);
    shutdownUi();
    m_pathTracer.reset();
    m_forward.reset();
    m_forwardPreparation.reset();
    m_obsoleteForward.clear();
    m_forwardBaking.reset();
    m_forwardReflections.reset();
    m_forwardStandaloneReflections.reset();
    m_forwardExposure.reset();
    m_forwardFailure.clear();
    m_forwardSupported = false;
    m_forwardRaySupported=false;
    m_rasterSky.reset();
    m_rasterSkyReady = false;
    m_postProcessing.reset();
    m_exposureState.reset();
    m_tracerUpAxis = {};
    m_postFailure.clear();
    m_failedPostKey.clear();
    m_ngx.reset();
    m_raster.shutdownGpu();
    m_hostPasses.destroy();
    m_particles.reset();
    m_particleFrame = {};
    m_particleClock = {};
    m_pipelines.reset();
    m_activePreparationKey.clear();
    m_failedPreparationKey.clear();
    m_preparationFailure.clear();
    m_loading = m_rasterPreparing = false;
    m_localSourcesSeen = m_emissiveSourcesSeen = false;
    m_reconstructionFailureMask = 0;
    m_reconstructionFailureKey.clear();
    m_reconstructionFailure.clear();
    if (m_device) {
      for (auto &frame : m_frames) {
        if (frame.fence)
          vkDestroyFence(m_device, frame.fence, nullptr);
        if (frame.imageAvailable)
          vkDestroySemaphore(m_device, frame.imageAvailable, nullptr);
        for (auto semaphore : frame.generatedAvailable)
          if (semaphore)
            vkDestroySemaphore(m_device, semaphore, nullptr);
        if (frame.presented)
          vkDestroyFence(m_device, frame.presented, nullptr);
        frame = {};
      }
      if (m_commandPool) {
        vkDestroyCommandPool(m_device, m_commandPool, nullptr);
      }
      if (m_latencySemaphore)
        vkDestroySemaphore(m_device, m_latencySemaphore, nullptr);
      m_latencySemaphore = VK_NULL_HANDLE;
      m_lowLatencySupported = m_lowLatencyActive = false;
      m_antiLagSupported = m_antiLagActive = false;
      m_antiLagUpdate = nullptr;
      m_getLatencyTimings = nullptr;
      m_gpuTimers.shutdown();
      m_frameStamps.shutdown();
      m_latencyRecorder.reset();
      MemoryRelease::drain();
      upscale::xess::unregisterDevice(m_device);
      vkDestroyDevice(m_device, nullptr);
    }
    if (m_surface) {
      vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
    }
    if (m_instance) {
      vkDestroyInstance(m_instance, nullptr);
    }
    m_commandPool = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_physicalDevice = VK_NULL_HANDLE;
    m_surface = VK_NULL_HANDLE;
    m_instance = VK_NULL_HANDLE;
  }
} // namespace remix
