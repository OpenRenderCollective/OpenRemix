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

#pragma once

#include "pathtrace/renderer.h"
#include "forward/renderer.h"
#include "particles/renderer.h"
#include "platform/gpu_frames.h"
#include "platform/frame_latency.h"
#include "platform/frame_stamps.h"
#include "platform/gpu_timers.h"
#include "platform/present_queue.h"
#include "platform/render_thread.h"
#include "platform/window.h"
#include "raster/renderer.h"
#include "runtime/frame_generation.h"
#include "runtime/hdr_output.h"
#include "runtime/host_passes.h"
#include "runtime/pipelines.h"
#include "runtime/profiles.h"
#include "runtime/raw_light.h"
#include "runtime/screenshot.h"
#include "runtime/texture_link.h"
#include "runtime/xr_resolve.h"
#include "runtime/xr_session.h"
#include "ui/menu_shortcut.h"
#include "ui/profiles.h"
#include "ui/status.h"
#include "scene/free_camera.h"
#include "scene/up_axis.h"
#include <remix/remix_c.h>
#include <remix/remix_editor_ext.h>
#include <remix/remix_xr_ext.h>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

struct ImGuiContext;

namespace remix {
  class FrameSnapshot;
  namespace sky {
    class Renderer;
  }
  class RemixNativeRuntime {
  public:
    RemixNativeRuntime();
    ~RemixNativeRuntime();
    RemixNativeRuntime(const RemixNativeRuntime &) = delete;
    RemixNativeRuntime &operator=(const RemixNativeRuntime &) = delete;

    remixapi_ErrorCode initialize(const remixapi_StartupInfo &info);
    remixapi_ErrorCode shutdown();
    // Statistics getters. With asynchronous presentation they return the last
    // completed frame's values: live when the render thread is idle, otherwise
    // those published when Present handed the current frame over.
    upscale::Statistics reconstructionStatistics() const;
    postfx::Statistics postProcessingStatistics() const {
      if (const auto *busy = busyState())
        return busy->post;
      return m_forward          ? m_forward->statistics().postProcessing
             : m_postProcessing ? m_postProcessing->statistics()
                                : postfx::Statistics{};
    }
    std::string reflectionProbeReport() const;
    forward::Statistics::CpuRecording forwardCpuRecording() const;
    remixapi_BakeStatisticsEXT bakingStatistics() const {
      const auto forward = forwardStatistics();
      auto statistics = forward.baking;
      statistics.supported = m_forwardRaySupported;
      statistics.reflectionRequested = forward.authoredReflections.requested;
      statistics.reflectionPending = forward.authoredReflections.pending;
      statistics.reflectionActive = forward.authoredReflections.active;
      statistics.reflectionFailed = forward.authoredReflections.failed;
      return statistics;
    }
    const std::string &postProcessingFailure() const { return m_postFailure; }
    remixapi_ErrorCode present(const remixapi_PresentInfo *info);
    // NVIDIA Reflex or AMD Anti-Lag (a device has at most one).
    bool lowLatencySupported() const { return m_lowLatencySupported || m_antiLagSupported; }
    // The device builds opacity micromaps (rtx.native.pathtrace.opacityMicromaps).
    bool opacityMicromapsSupported() const { return m_opacityMicromaps; }
    remixapi_ErrorCode requestScreenshot(const char *path);
    // A screenshot set (PresentedScreenshot::requestSet) in the profiles
    // directory's screenshots folder, named by the local time.
    remixapi_ErrorCode requestScreenshotSet();
    void completeScreenshot();
    // remixapi_ReadPresentedImageEXT: the last-frame snapshot, read back now.
    remixapi_ErrorCode readPresentedImage(remixapi_PresentedImageEXT &image);
    const PresentedScreenshot &screenshot() const { return m_screenshot; }
    int configureSharedFrame(remixapi_EditorSharedFrame &frame);
    // Raw light output into a Direct3D 11 host's textures (runtime/raw_light.cpp).
    remixapi_ErrorCode configureRawLight(const remixapi_RawLightOutputEXT *output);
    remixapi_ErrorCode setRawLightFrame(const remixapi_RawLightFrameEXT &frame);
    remixapi_ErrorCode rawLightStatus(remixapi_RawLightStatusEXT &status);
    bool modsDisabled() const { return m_disableMods; }
    bool isHeadless() const { return m_headless; }
    // Diagnostics' text input test field (ui/diagnostics.cpp), as on Metal.
    char *uiInput() { return m_input; }
    size_t uiInputSize() const { return sizeof(m_input); }
    bool isInitialized() const { return m_initialized; }
    uint64_t presentationCount() const {
      if (const auto *busy = busyState())
        return busy->presentations;
      return m_presentationCount;
    }
    remixapi_FramePerformanceEXT framePerformance() const {
      if (const auto *busy = busyState())
        return busy->performance;
      return m_framePerformance;
    }
    remixapi_FrameBreakdownEXT frameBreakdown() const {
      if (const auto *busy = busyState())
        return busy->breakdown;
      return m_frameBreakdown;
    }
    // GPU pass timers ("rtx.native.gpuPassTimers"): the newest completed frame.
    const gpu::FrameTimings &gpuPassTimings() const {
      if (const auto *busy = busyState())
        return busy->gpuTimings;
      return m_gpuTimers.latest();
    }
    // Diagnostic digest of the last traced frame's GPU inputs (REMIX_FRAME_DIGEST).
    uint64_t frameDigest() const {
      if (const auto *busy = busyState())
        return busy->digest;
      return (m_pathTracer ? m_pathTracer->frameDigest() : 0) * 31 + renderer().profile().digest;
    }
    // Asynchronous presentation ("rtx.native.asyncPresent"), for Diagnostics.
    struct AsyncPresentStatistics {
      bool active = false;
      // Caller thread, one Present: waiting for the render thread to finish
      // the previous frame (the handoff), settings/swapchain/pipelines/UI
      // setup, frame capture (publishFrame), the developer UI build (part of
      // setup), and the whole call (all of the above).
      double waitMilliseconds = 0, setupMilliseconds = 0, captureMilliseconds = 0;
      double uiMilliseconds = 0, callMilliseconds = 0;
      // Render thread, one frame: scene preparation through queue present.
      double renderMilliseconds = 0;
      uint64_t handedOff = 0; // frames handed to the render thread
      uint64_t rendered = 0;  // of those, frames the render thread presented
    };
    struct PreparationStatus {
      bool pending, loading;
      pipeline::Statistics pipelines;
      std::string failure;
    };
    PreparationStatus preparationStatus() const {
      return {preparationPending(), m_loading, m_pipelines ? m_pipelines->statistics() : pipeline::Statistics{},
              m_preparationFailure};
    }
    std::string pipelineReport() const { return m_pipelines ? m_pipelines->report() : std::string("no device\n"); }
    bool hasStartedFrame() const {
      if (const auto *busy = busyState())
        return busy->frameStarted;
      return m_frameStarted;
    }
    bool hasFailed() const { return m_failed; }
    // The API's scene: every resource call, DrawInstance and retained update.
    RasterRenderer &raster() { return m_raster; }
    // remix_texture_link_ext.h (runtime/texture_link.cpp).
    remixapi_ErrorCode openTextureLink(const remixapi_TextureLinkInfoEXT &info, remixapi_TextureLinkHandle &out);
    remixapi_ErrorCode closeTextureLink(remixapi_TextureLinkHandle link);
    remixapi_ErrorCode createLinkedTexture(remixapi_TextureLinkHandle link, const remixapi_LinkedTextureInfoEXT &info,
                                           const remixapi_TextureLinkCopyEXT &copy, remixapi_TextureHandle &out);
    remixapi_ErrorCode updateLinkedTexture(remixapi_TextureLinkHandle link, remixapi_TextureHandle handle,
                                           const remixapi_TextureLinkCopyEXT &copy);
    // Whether this process is near its share of video memory (USD mods).
    bool videoMemoryShort();
    HostPasses &hostPasses() { return m_hostPasses; }
    RemixSdlWindow &window() { return m_window; }
    remixapi_FeatureAvailability getFeatureAvailability() const;
    remixapi_DenoisingCapabilitiesEXT denoisingCapabilities() const { return m_denoiseCapabilities; }
    remixapi_ShadowStatisticsEXT shadowStatistics() const;
    remixapi_LocalLightStatisticsEXT localLightStatistics() const;
    remixapi_LocalLightGuidingStatisticsEXT localLightGuidingStatistics() const;
    remixapi_LocalLightSetStatisticsEXT localLightSetStatistics() const;
    remixapi_CameraCullingStatisticsEXT cameraCullingStatistics() const;
    remixapi_DenoisingStatisticsEXT denoisingStatistics() const;
    remixapi_ErrorCode selectBackend(const char *value);
    remixapi_ErrorCode configureTracing(const char *key, const char *value);
    // remixapi_SetConfigDefaultEXT: a host's default (config::Profiles::setDefault).
    remixapi_ErrorCode configureDefault(const char *key, const char *value);
    remixapi_BackendCapabilitiesEXT backendCapabilities() const;
    // remix_sky_ext.h: the game's control over the sky (under the API lock),
    // and what the sky did last frame.
    config::SkyControl &skyControl() { return m_skyControl; }
    config::SkyState skyState() const;
    remixapi_TracingStatisticsEXT tracingStatistics() const;
    remixapi_SharcStatisticsEXT sharcStatistics() const;
    // Low latency: asked for by the setting, and in effect (the path tracing
    // backend or frame generation).
    bool latencyRequested() const { return m_lowLatencyRequested; }
    bool latencyActive() const { return m_lowLatencyActive || m_antiLagActive; }
    // The raster renderer's last prepare() (read while the render thread may
    // be writing it: diagnostics only).
    RasterRenderer::Profile rasterProfile() const { return renderer().completedProfile(); }
    RasterRenderer::Profile takeWorstRasterProfile() { return renderer().takeWorstProfile(); }
    RasterRenderer::TextureCosts takeTextureCosts() { return renderer().takeTextureCosts(); }
    // How long the Present just made waited for the render thread, and the
    // frame it waited for: the render thread's whole time on it and its parts.
    double asyncCallerWait() const { return m_asyncCaller.waitMilliseconds; }
    struct WaitedFrame {
      double render = 0, present = 0, record = 0, fence = 0, acquire = 0, submit = 0, queuePresent = 0, release = 0;
      double scene = 0, setup = 0, queueLock = 0;
      // Of record: the raster renderer's preparation, the tracer's surfaces
      // (materials within), acceleration structures, tables and passes, and
      // within those its geometry, uploads and allocations.
      double raster = 0, surfaces = 0, material = 0, traceAccel = 0, table = 0, passes = 0, composite = 0;
      double geometry = 0, upload = 0, allocation = 0;
      uint64_t bufferAllocations = 0, memoryAllocations = 0;
    };
    WaitedFrame waitedFrame() const { return m_waitedFrame; }
    // How long the last Present's low latency sleep held the host.
    double latencySleepMilliseconds() const { return m_latencySleepMilliseconds; }
    // Frame latency statistics (timings.txt; the Latency panel uses uiLatency).
    latency::Summary latencySummary() const { return m_latencyRecorder.summary(); }
    // The caller's side of the last asynchronous Present (inactive otherwise).
    AsyncPresentStatistics asyncCallerStatistics() const { return m_previousAsyncCaller; }
    remixapi_ErrorCode configureSetting(const char *key, const char *value);
    // GetVramStats, gated by the "Report VRAM statistics" setting.
    remixapi_ErrorCode vramStatistics(remixapi_VramStats &stats) const;
    remixapi_UIState uiState() const { return m_uiState; }
    void setUiState(remixapi_UIState state) {
      m_uiState = state;
      if (state == REMIXAPI_UI_STATE_NONE) {
        m_window.setGuiCapture(false, false);
      }
    }
    // After each event pump (remixapi_PumpEvents): the panel's own shortcut.
    void menuShortcut() {
      if (ui::menuShortcut(m_window, m_profiles, m_profileUi, m_uiState != REMIXAPI_UI_STATE_NONE))
        setUiState(m_uiState == REMIXAPI_UI_STATE_NONE ? REMIXAPI_UI_STATE_ADVANCED : REMIXAPI_UI_STATE_NONE);
      // The screenshot shortcut, or the panel's button (taken here: a request
      // may wait for the render thread, which draws the panel).
      if (ui::screenshotShortcut(m_window, m_profiles, m_profileUi, m_uiState != REMIXAPI_UI_STATE_NONE) ||
          std::exchange(m_screenshotButton, false))
        requestScreenshotSet();
    }
    scene::FreeCameraState &freeCamera() { return m_freeCamera; }
    const scene::FreeCameraState &freeCamera() const { return m_freeCamera; }

    // OpenXR (runtime/xr_session.h, remix_xr_ext.h).
    bool xrActive() const { return m_xr && m_xr->status().session; }
    xr::Status xrStatus() const { return m_xr ? m_xr->status() : xr::Status{}; }
    remixapi_ErrorCode xrHandles(remixapi_XrHandlesEXT &handles) const;
    remixapi_ErrorCode xrBeginFrame(remixapi_XrFrameEXT &frame);
    remixapi_ErrorCode xrClaimSession(bool &renewed);
    // remixapi_XrSetUiLayerEXT: taken by the next frame (xrWaitFrame).
    void xrSetUiLayer(const remixapi_XrUiLayerEXT &layer);
    void xrSetUnitsPerMeter(float unitsPerMeter) { m_xrUnitsPerMeter = unitsPerMeter; }
    void xrRecenter() {
      if (m_xr)
        m_xr->recenter();
    }

  private:
    struct QueueSelection {
      VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
      uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    };
    remixapi_ErrorCode createInstance();
    remixapi_ErrorCode selectPhysicalDevice(QueueSelection &selection) const;
    remixapi_ErrorCode createDevice(const QueueSelection &selection);
    remixapi_ErrorCode createSwapchain();
    remixapi_ErrorCode recreateSwapchain();
    remixapi_ErrorCode createFrameResources();
    remixapi_ErrorCode createAttachments();
    remixapi_ErrorCode recordFrame(uint32_t imageIndex, scene::TraceFrame *traceScene,
                                   const GeneratedImages &generated = {});
    // Synchronous presentation: the whole frame on the calling thread.
    remixapi_ErrorCode presentFrame(const remixapi_PresentInfo *info);
    // Asynchronous presentation. presentAsync runs on the caller's thread with
    // the render thread idle: setup, frame capture (publishFrame into
    // m_frameScene), developer UI build, published statistics, handoff.
    // renderFrame runs on the render thread without the API mutex and touches
    // only render-owned state (see the members below).
    remixapi_ErrorCode presentAsync(const remixapi_PresentInfo *info, std::chrono::steady_clock::time_point start,
                                    double waited);
    void renderFrame();
    // Waits until the render thread has finished its frame (zero when it never
    // ran). Returns the milliseconds waited.
    double waitRenderThread();
    // Render thread idle: moves the GPU state between the API's renderer and
    // the published frame's, and restarts the static set's epoch.
    void switchPresentation(bool async);
    // What the statistics getters return while the render thread works: the
    // last completed frame's values, taken at the handoff. Written and read
    // under the API mutex only.
    struct Published {
      forward::Statistics forward;
      remixapi_FramePerformanceEXT performance{};
      remixapi_FrameBreakdownEXT breakdown{};
      uint64_t presentations = 0, digest = 0;
      bool frameStarted = false;
      upscale::Statistics upscaling;
      postfx::Statistics post;
      remixapi_TracingStatisticsEXT tracing{};
      remixapi_SharcStatisticsEXT sharc{};
      remixapi_ShadowStatisticsEXT shadow{};
      remixapi_LocalLightStatisticsEXT localLight{};
      remixapi_LocalLightSetStatisticsEXT localLightSet{};
      remixapi_CameraCullingStatisticsEXT cameraCulling{};
      remixapi_LocalLightGuidingStatisticsEXT guiding{};
      remixapi_DenoisingStatisticsEXT denoising{};
      RasterRenderer::MemoryStatistics memory;
      gpu::FrameTimings gpuTimings;
    };
    void publishState();
    forward::Statistics forwardStatistics() const;
    // Non-null while the render thread works on a frame. Only Present hands a
    // frame over, under the API mutex, so a caller holding the mutex that sees
    // null keeps the render thread idle until it releases the mutex.
    const Published *busyState() const { return m_asyncActive && !m_renderThread.idle() ? &m_published : nullptr; }
    // The renderer that owns the GPU state and the frame being rendered: the
    // API's own (synchronous presentation) or the published frame's.
    RasterRenderer &renderer() { return m_asyncActive ? *m_frameScene : m_raster; }
    const RasterRenderer &renderer() const { return m_asyncActive ? *m_frameScene : m_raster; }
    remixapi_ErrorCode fail(VkResult result = VK_ERROR_UNKNOWN);
    void destroySharedFrame();
    void sharedBarrier(VkCommandBuffer command, bool acquire);
    // Outside a render pass, after the composite wrote the target's depth.
    void copySharedDepth(VkCommandBuffer command);
    // Raw light output (runtime/raw_light.cpp). enableRawLight: device
    // creation. submitFrame: the frame's vkQueueSubmit, under m_queueMutex;
    // adds the host's fence to a frame that has an output. A frame that ends
    // without it signals the fence on its own (finishRawFrame on the thread
    // that renders, releasePendingRawFrame for one Present never took up), so
    // that the host never waits for nothing.
    bool deviceLuid(VkPhysicalDevice device, uint8_t *luid) const;
    std::string enableRawLight(VkPhysicalDevice device, std::vector<const char *> &extensions) const;
    void rawLightMessage(const std::string &message);
    void recordRawLight(VkCommandBuffer command, const RasterRenderer &raster);
    VkResult submitFrame(const VkSubmitInfo &submit, VkFence fence);
    void releaseRawFrame(const raw::Frame &frame);
    void finishRawFrame();
    void releasePendingRawFrame();
    bool drainRawLight(bool ending);
    void createRawTarget(VkExtent2D extent);
    void prepareRawTarget(VkCommandBuffer command);
    void destroyRawTarget();
    void destroyRawLight();
    void destroySwapchain();
    void destroyVulkan();
    bool supportsDeviceExtension(VkPhysicalDevice device, const char *name) const;
    std::string enableTextureLinks(VkPhysicalDevice device, std::vector<const char *> &extensions) const;
    // Sets m_hdr10Requested and m_hdrStatus.
    VkSurfaceFormatKHR chooseSurfaceFormat(const std::vector<VkSurfaceFormatKHR> &formats);
    // HDR10 output is wanted: the setting is on and Windows has HDR on for the
    // window's display (not headless; VK_EXT_swapchain_colorspace enabled).
    bool wantsHdr10() const;
    // The tone curve's peak and scale for displayColor (1 and 1 without HDR10).
    PathTracer::DisplayOutput displayOutput() const;
    VkPresentModeKHR choosePresentMode(const std::vector<VkPresentModeKHR> &modes) const;
    bool initializeUi();
    void shutdownUi();
    bool initializeUiVulkan();
    void shutdownUiVulkan();
    void drawUi(VkCommandBuffer commandBuffer);
    // The panel's settings tabs (all in ui/settings.cpp, dispatched by ui::Tab).
    void drawSettingsTab(int tab, config::Settings &settings);
    void drawDisplayTab(config::Settings &settings);
    void drawLightingTab(config::Settings &settings);
    void drawHostPassesOption(config::Settings &settings);
    void drawMaterialsTab(config::Settings &settings);
    void drawSkyTab(config::Settings &settings);
    void drawPostProcessTab(config::Settings &settings);
    void drawPerformanceTab(config::Settings &settings);
    void drawDiagnosticsTab(config::Settings &settings);
    void drawCaptureTab(config::Settings &settings);
    void drawTexturesTab(config::Settings &settings);
    void syncMaterialEditorOverrides();
    void drawTexturePickerOverlay();
    // The developer UI's view of the runtime (ui/status.h, runtime/ui_status.cpp):
    // the shared tabs ask through these what differs from the Metal runtime.
    bool reconstructionDenoises() const;
    ui::ReconstructionStatus uiReconstruction() const;
    ui::ReconstructionChoices uiReconstructionChoices() const;
    ui::FrameGenerationStatus uiFrameGeneration() const;
    ui::LatencyStatus uiLatency() const;
    ui::SkyStatus uiSky() const;
    ui::PostStatus uiPost() const;
    ui::HdrStatus uiHdr() const;
    ui::ScreenshotStatus uiScreenshots() const;
    void uiTakeScreenshot();
    ui::DeviceStatus uiDevice() const;
    ui::PreparationStatus uiPreparation() const;
    ui::PresentStatus uiPresent() const;
    ui::PathInspectionStatus uiPathInspection() const;
    void uiInspectPixel(int x, int y);
    bool gpuTimersSupported() const { return m_gpuTimers.supported(); }
    bool hostPassesSupported() const { return true; }
    bool textureCompressionSupported() const { return m_textureCompression; }
    size_t pendingDrawCount() const { return renderer().pendingDrawCount(); }
    auto rasterMemoryStatistics() const { return renderer().memoryStatistics(); }
    VkImageView textureView(const scene::Texture *texture) const {
      const VkImageView view = m_raster.textureView(texture);
      return view != VK_NULL_HANDLE
                 ? view
                 : (m_asyncActive && m_frameScene ? m_frameScene->textureView(texture) : VK_NULL_HANDLE);
    }
    // A texture's image view for the developer UI (ui::addTexture), null when it has none.
    const void *uiTextureView(const scene::Texture *texture) const { return textureView(texture); }
    const std::unordered_map<uint64_t, std::shared_ptr<scene::Texture>> &textures() const {
      return m_raster.textures();
    }
    const std::unordered_map<std::filesystem::path, std::weak_ptr<scene::Texture>> &texturePaths() const {
      return m_raster.paths();
    }
    void drawGpuPassTimings(bool enabled);
    void applySettings();
    void prepareSettings();
    void preparePostProcessing();
    void presented();
    void retireTracer(std::unique_ptr<PathTracer> tracer, std::shared_ptr<void> depth);
    bool preparationPending() const;
    // Frame generation ("rtx.native.frameGeneration", runtime/frame_generation.h).
    // prepareFrameGeneration: Present setup (render thread idle): creates the
    // feature for the current swapchain and render size and reports whether
    // this frame can generate. DLSS's is created there; FSR's compiles
    // pipelines and is prepared on the pipeline service's worker
    // (m_frameGenerationPreparation). acquireGenerated: the frame's second swapchain
    // image. recordFrameGeneration: the end of the frame's command buffer.
    // presentImages: hands the frame's images to the presenter thread, which
    // shows them as the GPU finishes the frame: the generated ones first, the
    // rendered one last, at even steps of the frame. Those presents overlap the
    // next frames' work on the other threads, so every use of the queue and of
    // the swapchain is made under m_queueMutex (acquireImage polls under it
    // instead of blocking in the driver). finishDeferredPresent waits for the
    // presenter (before the swapchain or the device goes); takeDeferredResult
    // acts on what its presents returned.
    void takeDeferredResult();
    VkResult acquireImage(VkSemaphore semaphore, uint64_t timeoutNanoseconds, uint32_t &imageIndex);
    // NVIDIA Reflex (VK_NV_low_latency2, "rtx.native.lowLatency"). The driver
    // is told where each frame's phases begin and end (latencyMarker) and, once
    // per frame after Present, holds the host back until rendering it will not
    // queue it behind the GPU (latencySleep): the host's next frame then starts
    // from fresher input. applyLatencyMode: render thread idle.
    remixapi_ErrorCode presentUnpaced(const remixapi_PresentInfo *info);
    void applyLatencyMode();
    // Ends the host's frame: the low latency hold (Anti-Lag's input stage or
    // reflexSleep), then the next frame's number and start.
    void latencySleep();
    void reflexSleep();
    // Whether the driver's low latency mode should be on now.
    bool latencyWanted() const;
    void latencyMarker(VkLatencyMarkerNV marker, uint64_t frame);
    // AMD Anti-Lag (VK_AMD_anti_lag), the same setting on AMD drivers: the
    // INPUT stage where the host's frame begins (latencySleep; the driver may
    // block there), the PRESENT stage as that frame's rendered image goes to
    // presentation (presentImages), both with the frame's index.
    void antiLagUpdate(VkAntiLagStageAMD stage, uint64_t frame);
    // "openremix_framegen.log" beside the runtime library, written once frame
    // generation has been asked for: the device, each swapchain, every change
    // of status and, every few seconds, the counters. What a user sends when
    // generated frames do not appear. logFrameGenerationState: once a Present,
    // on the caller's thread.
    void logFrameGeneration(const char *format, ...);
    void logFrameGenerationState();
    void prepareFrameGeneration();
    GeneratedImages acquireGenerated();
    void recordFrameGeneration(VkCommandBuffer command, uint32_t realIndex, const GeneratedImages &generated);
    VkResult presentImages(uint32_t realIndex, const GeneratedImages &generated);
    void finishDeferredPresent();
    static bool processEvent(const SDL_Event *event, void *userData);
    // The UI's input, fed to ImGui where its frame is built (drawUi).
    void applyUiEvents();
    void updateFreeCamera();
    // OpenXR per frame (runtime/xr_frame.cpp): begin the frame where no host
    // module did and apply its cameras; the eyes' resolve before the HUD; the
    // frame's end after it is submitted (or abandoned).
    void xrWaitFrame();
    void xrPrepareFrame();
    void xrRecord(VkCommandBuffer buffer, VkImage target, VkImageLayout layout);
    void xrEndFrame();
    // The host's UI as the headset's quad layer (runtime/xr_ui.cpp): whether this
    // frame draws it, and its recording (outside a render pass, after the HUD).
    bool xrUiWanted() const;
    void xrRecordUi(VkCommandBuffer buffer);
    void xrDestroyUi();
    bool xrResolving() const;
    // Forward+ with each eye rendered on its own (runtime/xr_eyes.cpp): the
    // frame is the first eye's; the second is drawn into its own images.
    bool xrSeparateEyes() const;
    // The target sized for an eye: Forward+ chosen with each eye on its own,
    // whether or not its renderer is ready (one being made for the new size
    // must not change the size back).
    bool xrEyeSizedTarget() const;
    bool createXrSecondEye();
    void destroyXrSecondEye();
    VkImage xrRecordSecondEye(VkCommandBuffer buffer); // outside a render pass; null: not drawn
    struct XrSecondEye {
      VkImage color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
      VkDeviceMemory colorMemory = VK_NULL_HANDLE, depthMemory = VK_NULL_HANDLE;
      VkImageView colorView = VK_NULL_HANDLE, depthView = VK_NULL_HANDLE;
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
    };
    std::array<XrSecondEye, gpuFrameCount> m_xrSecondEye{};
    VkExtent2D m_xrSecondEyeExtent{};
    VkFormat m_xrSecondEyeFormat = VK_FORMAT_UNDEFINED;
    // XR's frame target (runtime/xr_target.cpp): offscreen images at the
    // headset's pixel density (rtx.native.xr.resolution) in place of the
    // window's, blitted into the window's image before Present.
    VkExtent2D xrTargetExtent() const;
    bool xrTargetStale() const;
    bool createXrTarget(VkExtent2D extent);
    void destroyXrTarget();
    void xrBlitToWindow(VkCommandBuffer buffer, uint32_t imageIndex);
    // The developer UI over XR's frame target, as the window shows it (ui/debug_ui.cpp).
    void fitUiToXrTarget();
    int m_uiEventsAdjusted = 0;
    // The window's swapchain size (the frame's target's size without XR's).
    VkExtent2D windowExtent() const { return m_windowImages.empty() ? m_swapchainExtent : m_windowExtent; }
    // Particle emitters (runtime/particles.cpp). publishParticles: Present
    // setup (render thread idle): the registry's frame for the render thread
    // and the last completed frame's statistics for the registry.
    // simulateParticles: the frame's compute passes, outside a render pass;
    // true when drawParticles has something to draw inside the target pass,
    // after the world layer (it captures the scene's depth first if no one has).
    void publishParticles();
    bool simulateParticles(VkCommandBuffer buffer);
    void drawParticles(VkCommandBuffer buffer, VkRenderPassBeginInfo &pass);

    RemixSdlWindow m_window;
    RasterRenderer m_raster;
    // Asynchronous presentation. Ownership while the render thread works on a
    // frame (between Present's handoff and the next waitRenderThread):
    // - API mutex holders (every API call): m_raster (the API's scene), the
    //   profiles and settings, m_uiState, the window, m_published.
    // - The render thread: m_frameScene (the published frame, the static set
    //   replica and the GPU state), the tracer, post-processing, frame slots,
    //   command buffers, the swapchain images, m_queue, the screenshot readback,
    //   the last-frame snapshot, the ImGui draw data and the per-frame
    //   statistics (m_framePerformance, m_frameBreakdown, m_staticStatistics,
    //   m_presentationCount, m_frameStarted, m_asyncRender).
    // - Written by Present's setup only (render thread idle) and read by the
    //   render thread: settings derived for the frame (m_traceOptions,
    //   m_loading, m_backend, m_clearColor, ...), the swapchain and passes.
    // m_failed is atomic: the render thread may fail a frame while API calls
    // check it.
    std::unique_ptr<RasterRenderer> m_frameScene;
    RenderThread m_renderThread;
    bool m_asyncActive = false;
    Published m_published;
    AsyncPresentStatistics m_asyncCaller, m_previousAsyncCaller; // caller-owned
    AsyncPresentStatistics m_asyncRender;                        // render-owned
    struct Handoff {
      double callerMilliseconds = 0;                   // setup and capture on the caller's thread
      bool memoryStatistics = false;                   // take m_renderedMemory ("Report VRAM statistics")
    } m_handoff;                                       // caller writes before the handoff; render thread reads
    RasterRenderer::MemoryStatistics m_renderedMemory; // render-owned: after its last frame
    scene::FreeCameraState m_freeCamera;
    std::shared_ptr<upscale::Ngx> m_ngx;
    std::unique_ptr<PathTracer> m_pathTracer;
    std::unique_ptr<forward::Renderer> m_forward;
    // Map bake ownership survives target recreation, but not backend exit or
    // device destruction. Preparation workers only retain this shared owner.
    std::shared_ptr<forward::bake::Controller> m_forwardBaking;
    std::shared_ptr<forward::probes::Authoring> m_forwardReflections;
    std::shared_ptr<forward::probes::StandaloneCapture> m_forwardStandaloneReflections;
    std::shared_ptr<postfx::State> m_forwardExposure;
    struct PreparedForward {
      pipeline::PreparationQueue::Ticket job;
      std::unique_ptr<forward::Renderer> renderer;
      forward::Options options;
    };
    std::shared_ptr<PreparedForward> m_forwardPreparation;
    std::vector<std::shared_ptr<PreparedForward>> m_obsoleteForward;
    std::string m_forwardFailure;
    forward::Options m_forwardAttempt;
    bool prepareForwardSettings();
    // The caller has drained GPU work, or the device is lost.
    void retireForward(bool preserveBaking = false);
    // The raster backend's NUMOS sky (raster_sky.cpp): recordRasterSky before
    // the target pass, false without a sky this frame; compositeRasterSky after
    // the world's layers, inside the pass, which it leaves and re-enters.
    bool recordRasterSky(VkCommandBuffer buffer, RasterRenderer &raster);
    void compositeRasterSky(VkCommandBuffer buffer, RasterRenderer &raster, VkRenderPassBeginInfo &pass);
    std::shared_ptr<sky::Renderer> m_rasterSky;
    std::string m_rasterSkyFailure;
    scene::Matrix m_rasterSkyView{}, m_rasterSkyProjection{};
    bool m_rasterSkyReady = false, m_rasterSkyActive = false;
    scene::UpAxisDetector m_rasterUpAxis;
    // The retired path tracer's detection, for the one that replaces it.
    scene::UpAxisDetector m_tracerUpAxis;
    std::shared_ptr<postfx::State> m_exposureState;
    std::unique_ptr<postfx::Renderer> m_postProcessing;
    struct PreparedPost {
      pipeline::PreparationQueue::Ticket job;
      std::unique_ptr<postfx::Renderer> renderer;
      std::string key;
    };
    std::shared_ptr<PreparedPost> m_postPreparation;
    std::vector<std::shared_ptr<PreparedPost>> m_obsoletePost;
    std::string m_postFailure, m_failedPostKey;
    TraceOptions m_postOptions;
    uint64_t m_postGeneration = 0;
    std::unique_ptr<pipeline::Service> m_pipelines;
    struct PreparedConfiguration {
      pipeline::PreparationQueue::Ticket job;
      std::unique_ptr<PathTracer> tracer;
      std::shared_ptr<void> depth;
      std::string key;
      uint64_t generation{}, revision{};
      std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    };
    std::shared_ptr<PreparedConfiguration> m_preparation;
    // Obsolete jobs may still be inside an uncancellable driver call. They
    // cannot activate, and must keep their dependencies until completion.
    std::vector<std::shared_ptr<PreparedConfiguration>> m_obsoletePreparations;
    std::string m_activePreparationKey, m_failedPreparationKey, m_preparationFailure;
    pipeline::LatestConfiguration m_configurationRevision;
    uint64_t m_preparationGeneration = 0;
    bool m_loading = false, m_rasterPreparing = false;
    uint32_t m_reconstructionFailureMask = 0;
    std::string m_reconstructionFailureKey, m_reconstructionFailure;
    bool m_localSourcesSeen = false, m_emissiveSourcesSeen = false;
    // When an upscaler profile first met a non-perspective camera (a menu or
    // loading screen) with no renderer yet: prepareSettings holds the first
    // preparation for the world's camera, within a bound.
    std::chrono::steady_clock::time_point m_worldCameraWait{};
    bool m_worldCameraHold = false; // holding now: not loading, nothing pending
    std::shared_ptr<std::atomic<unsigned>> m_ngxPreparing = std::make_shared<std::atomic<unsigned>>(0);
    TraceOptions m_traceOptions;
    config::Profiles m_profiles;
    config::Settings m_appliedSettings;
    ui::ProfileUi m_profileUi;
    uint64_t m_sharcReset = 0;
    uint32_t m_targetBackend = 0;
    bool m_backendFailed = false;
    uint32_t m_backend = 0, m_requestedBackend = 0, m_instanceApiVersion = VK_API_VERSION_1_1;
    bool m_traceSupported = false;
    // The path tracer traverses CPU-built structures (no ray queries, or
    // REMIX_SOFTWARE_RAY_QUERY=1); m_rayQueries: enabled on m_device.
    bool m_softwareRayQuery = false, m_rayQueries = false;
    bool m_forwardSupported = false;
    bool m_forwardRaySupported = false;
    bool m_fragmentAtomics = false;
    bool m_textureCompression = false; // textureCompressionBC enabled on m_device.
    std::string m_textureLinkUnavailable = "not started"; // empty: supported
    std::unique_ptr<TextureLinks> m_textureLinks;         // from the first link on
    bool m_opacityMicromaps = false;   // VK_EXT_opacity_micromap enabled on m_device.
    bool m_deviceFault = false;        // VK_EXT_device_fault enabled.
    bool m_memoryBudget = false;       // VK_EXT_memory_budget queries available.
    uint32_t m_memoryShortFrames = 0;
    bool m_memoryShort = false;
    remixapi_DenoisingCapabilitiesEXT m_denoiseCapabilities{.structSize = sizeof(remixapi_DenoisingCapabilitiesEXT)};
    std::string m_traceUnavailable;
    // Why the NUMOS sky cannot run on the device, or empty.
    std::string m_skyUnavailable;
    config::SkyControl m_skyControl;
    PresentedScreenshot m_screenshot;
    bool m_screenshotButton = false; // the post-processing tab's button, for menuShortcut
    // The diagnostics tab's path inspector (PathTracer::inspectPixel).
    bool m_inspecting = false;
    int m_inspectX = -1, m_inspectY = -1;
    void drawPathInspector();
    bool m_screenshotSupported = false;
    std::shared_ptr<FrameSnapshot> m_lastFrame;
    HostPasses m_hostPasses; // remixapi_HostPassEXT replay; needs the snapshot's swapchain usage
    // Particles: render-owned, except the frame Present publishes (render thread idle).
    std::unique_ptr<particles::Renderer> m_particles;
    scene::ParticleFrame m_particleFrame;
    std::chrono::steady_clock::time_point m_particleClock{}, m_particleStart = std::chrono::steady_clock::now();
    uint32_t m_particleUpAxis = 2; // the up axis the last traced frame resolved
    bool m_snapshotSupported = false, m_snapshotAllocationFailed = false;
    bool m_initialized = false;
    uint64_t m_presentationCount = 0;
    std::chrono::steady_clock::time_point m_lastPresentation{};
    double m_longestPresentationGap = 0;
    remixapi_FramePerformanceEXT m_framePerformance{.structSize = sizeof(remixapi_FramePerformanceEXT)};
    remixapi_FrameBreakdownEXT m_frameBreakdown{.structSize = sizeof(remixapi_FrameBreakdownEXT)};
    // Completed values of the previous attempt, for the Diagnostics panel.
    remixapi_FramePerformanceEXT m_previousPerformance{};
    remixapi_FrameBreakdownEXT m_previousBreakdown{};
    // The persistent static set of this and the previous attempt.
    PathTracer::StaticStatistics m_staticStatistics{}, m_previousStatic{};
    bool m_frameStarted = false;
    std::atomic<bool> m_failed{false};
    bool m_deviceLost = false;
    bool m_rebuild = false;
    bool m_recreateSurface = false;
    bool m_vsync = false;
    bool m_presenterVsync = false;
    // Frame generation, in generated frames per rendered frame (0: off).
    // Requested: the setting; presenter: what the swapchain was created for
    // (that many more images); m_generateCount: what this frame generates.
    uint32_t m_frameGenerationRequested = 0, m_presenterFrameGeneration = 0, m_generateCount = 0;
    bool m_frameGenerationReady = false, m_frameGenerationFailed = false;
    // "rtx.native.frameGenerationBackend", and the value prepareFrameGeneration
    // last acted on: a change replaces the object, and retries after a failure
    // of the other backend, through a new swapchain.
    upscale::FrameGenerationMode m_frameGenerationBackend = upscale::FrameGenerationMode::Auto,
                                 m_appliedFrameGenerationBackend = upscale::FrameGenerationMode::Auto;
    std::unique_ptr<FrameGeneration> m_frameGeneration;
    // An FSR object being made on the worker. Obsolete ones (the swapchain or
    // the request changed) may still be inside a driver call and are kept until
    // their job ends; they were never used by the GPU.
    struct PreparedFrameGeneration {
      pipeline::PreparationQueue::Ticket job;
      std::unique_ptr<FrameGeneration> generation;
      std::string key;
    };
    std::shared_ptr<PreparedFrameGeneration> m_frameGenerationPreparation;
    std::vector<std::shared_ptr<PreparedFrameGeneration>> m_obsoleteFrameGeneration;
    uint64_t m_frameGenerationGeneration = 0;
    std::string m_frameGenerationStatus;
    uint64_t m_generatedFrames = 0, m_duplicatedFrames = 0;
    // Rendered frames presented with fewer generated frames than asked for (no
    // free swapchain image in time), and the swapchain's present mode: what a
    // report of "no generated frames" needs first.
    uint64_t m_ungeneratedFrames = 0;
    VkPresentModeKHR m_presentMode = VK_PRESENT_MODE_FIFO_KHR;
    // The log's state: what was last written, the result of the last failed
    // acquire of a generated frame's image, and how late the presenter thread's
    // presents were at worst since the last line (microseconds).
    FILE *m_frameGenerationLog = nullptr;
    bool m_frameGenerationLogHeader = false;
    std::string m_loggedFrameGenerationStatus;
    std::chrono::steady_clock::time_point m_frameGenerationLogStart{}, m_frameGenerationLogged{};
    uint64_t m_loggedGenerated = 0, m_loggedDuplicated = 0, m_loggedUngenerated = 0, m_loggedPresentations = 0;
    int m_lastGeneratedAcquire = 0;
    std::atomic<int64_t> m_presentLateMicroseconds{0};
    // How long generated and rendered frames stayed up before the next present
    // replaced them (sums since the last line; the presenter thread's clock).
    std::atomic<int64_t> m_generatedShownMicroseconds{0}, m_renderedShownMicroseconds{0};
    std::atomic<uint32_t> m_generatedShownCount{0}, m_renderedShownCount{0};
    std::chrono::steady_clock::time_point m_renderedShownSince{}; // presenter thread only
    // Since the last line, in microseconds (min, max; sum and count where an
    // average is logged): how long each kind of frame stayed up, the host's
    // spacing of rendered frames, the GPU's time for a frame (submission to
    // completion) and the wait for the previous frame's images in presentImages.
    struct LogRange {
      std::atomic<int64_t> low{INT64_MAX}, high{0}, sum{0}, change{0}, last{-1};
      std::atomic<uint32_t> count{0};
      void add(int64_t value) {
        if (const auto before = last.exchange(value); before >= 0)
          change += value > before ? value - before : before - value;
        for (auto v = low.load(); value < v && !low.compare_exchange_weak(v, value);) {
        }
        for (auto v = high.load(); value > v && !high.compare_exchange_weak(v, value);) {
        }
        sum += value;
        ++count;
      }
      // "min/average/max ~change" in ms (change: from one to the next, on
      // average: how unevenly they come); resets.
      std::string take() {
        const auto n = count.exchange(0);
        const double l = double(low.exchange(INT64_MAX)) / 1000, h = double(high.exchange(0)) / 1000,
                     a = double(sum.exchange(0)) / 1000 / (n ? n : 1),
                     c = double(change.exchange(0)) / 1000 / (n ? n : 1);
        char text[80];
        std::snprintf(text, sizeof(text), "%.1f/%.1f/%.1f ~%.1f", n ? l : 0., a, h, c);
        return text;
      }
    } m_logGenerated, m_logRendered, m_logHost, m_logGpu, m_logWait;
    bool m_lowLatencySupported = false, m_lowLatencyRequested = false, m_lowLatencyActive = false;
    // VK_NV_present_metering: a frame's images are presented together and the
    // driver shows them evenly spaced (presentImages), instead of the presenter
    // thread's timed presents. m_meteringRefused: presents whose configuration
    // the driver did not take (those frames are timed here), since the last line.
    // Its structure types by value: the Vulkan headers declare them only with
    // VK_ENABLE_BETA_EXTENSIONS.
    static constexpr auto presentConfigType = VkStructureType(1000613000);
    static constexpr auto presentMeteringFeaturesType = VkStructureType(1000613001);
    bool m_presentMeteringSupported = false;
    // VK_KHR_present_id's feature: each rendered frame's present carries the
    // frame number its latency markers were given.
    bool m_presentIdSupported = false;
    uint64_t m_lastPresentId = 0; // presenting thread, under m_queueMutex
    std::atomic<uint32_t> m_meteredFrames{0}, m_meteringRefused{0};
    // AMD Anti-Lag: active is written by applyLatencyMode (render thread idle).
    bool m_antiLagSupported = false, m_antiLagActive = false;
    PFN_vkAntiLagUpdateAMD m_antiLagUpdate = nullptr;
    PFN_vkSetLatencySleepModeNV m_setLatencySleepMode = nullptr;
    PFN_vkLatencySleepNV m_latencySleep = nullptr;
    PFN_vkSetLatencyMarkerNV m_setLatencyMarker = nullptr;
    PFN_vkGetLatencyTimingsNV m_getLatencyTimings = nullptr; // Reflex's own report (uiLatency)
    VkSemaphore m_latencySemaphore = VK_NULL_HANDLE; // timeline: the driver signals the end of a sleep
    uint64_t m_latencyValue = 0;
    double m_latencySleepMilliseconds = 0;
    // The host's recent interval between sleeps (smoothed), which bounds one.
    double m_latencyIntervalMilliseconds = 0;
    std::chrono::steady_clock::time_point m_latencySleptAt{};
    // The driver's sleep runs on a thread of its own, so that the host waits
    // for it only as long as a sleep is worth (vkLatencySleepNV itself blocks,
    // now and then for four frames' time).
    struct LatencySleeper {
      std::thread thread;
      std::mutex mutex;
      std::condition_variable wake, done;
      std::function<void()> job;
      bool busy = false, stop = false;
      // Set while the driver's sleep call is in progress, for latencyMarker:
      // the driver makes a marker wait for it.
      std::atomic<bool> sleeping{false};
      // Runs work on the thread and waits for it at most milliseconds; while
      // an earlier sleep is still running, waits for that one instead.
      void run(std::function<void()> work, double milliseconds);
      void idle();     // returns once no sleep is running
      void shutdown(); // idle, and the thread joined
      ~LatencySleeper() { shutdown(); }
    } m_latencySleeper;
    WaitedFrame m_waitedFrame;          // caller-owned: taken while the render thread is idle
    double m_queueLockMilliseconds = 0; // render-owned: the frame's wait for the queue mutex
    // The frame the host simulates (caller's thread) and the one being
    // rendered (copied at Present, read by the render thread).
    uint64_t m_latencyFrame = 0, m_latencyRenderFrame = 0;
    // The presents of frames with generated ones: a job a frame on its own
    // thread, at most two unfinished (the host is not held for a frame's images
    // to have been shown, only for those of the frame before it).
    // finishDeferredPresent waits for them all. m_paceClock: when the last
    // frame's first image was shown (presenter thread only).
    PresentQueue m_presenter;
    std::chrono::steady_clock::time_point m_paceClock{};
    std::recursive_mutex m_queueMutex;
    std::atomic<int> m_deferredResult{VK_SUCCESS};
    std::chrono::steady_clock::time_point m_lastRenderedPresent{};
    double m_renderedInterval = 0; // smoothed milliseconds between rendered frames
    remixapi_UIState m_uiState = REMIXAPI_UI_STATE_NONE;
    float m_clearColor[4] = {0.025f, 0.035f, 0.055f, 1.0f};
    char m_input[256] = {};
    ImGuiContext *m_gui = nullptr;
    // SDL calls an event watch on the thread that raised the event: an adopted
    // window's thread, or SDL's own (Windows' raw mouse input in relative mode),
    // while the UI frame is built on another. ImGui is not thread safe, so
    // events wait here for the frame (a text event's text copied: SDL frees it).
    struct UiEvent {
      SDL_Event event;
      std::string text;
    };
    std::mutex m_uiEventMutex;
    std::vector<UiEvent> m_uiEvents, m_uiEventsApplying;
    bool m_uiFrameBuilt = false; // drawUi(VK_NULL_HANDLE) completed an ImGui frame
    VkPhysicalDeviceProperties m_properties = {};
    VkInstance m_instance = VK_NULL_HANDLE;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    uint32_t m_queueFamily = VK_QUEUE_FAMILY_IGNORED;
    bool m_headless = false, m_disableProfiles = false, m_disableMods = false;
    VkImage m_sharedImage = VK_NULL_HANDLE;
    VkDeviceMemory m_sharedMemory = VK_NULL_HANDLE;
    VkSemaphore m_sharedReady = VK_NULL_HANDLE, m_sharedReleased = VK_NULL_HANDLE;
    // Shared frame version 2: the scene's depth, through a buffer.
    VkImage m_sharedDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory m_sharedDepthMemory = VK_NULL_HANDLE, m_sharedDepthBufferMemory = VK_NULL_HANDLE;
    VkBuffer m_sharedDepthBuffer = VK_NULL_HANDLE;
    // Version 3: the developer UI's layer, drawn by its own pass.
    VkImage m_sharedUiImage = VK_NULL_HANDLE;
    VkDeviceMemory m_sharedUiMemory = VK_NULL_HANDLE;
    VkImageView m_sharedUiView = VK_NULL_HANDLE;
    VkRenderPass m_sharedUiPass = VK_NULL_HANDLE;
    VkFramebuffer m_sharedUiFramebuffer = VK_NULL_HANDLE;
    bool m_sharedPresented = false;
    // Raw light output. m_rawPending: the next Present's frame (the caller's);
    // m_rawFrame: the one being rendered (render-owned, set while the render
    // thread is idle), empty once submitted. m_rawTarget: the image a
    // windowless frame is composited into. m_rawDrain: drainRawLight.
    std::string m_rawLightUnavailable = "not started";
    uint8_t m_adapterLuid[8] = {}; // remixapi_RawLightStartupEXT
    bool m_adapterWanted = false;
    std::unique_ptr<raw::Output> m_rawLight;
    std::optional<raw::Frame> m_rawPending, m_rawFrame;
    raw::Status m_rawStatus;
    bool m_rawRecorded = false, m_rawTargetReady = false, m_rawDrainPending = false;
    uint64_t m_rawLastWait = 0;
    VkFence m_rawDrain = VK_NULL_HANDLE;
    VkImage m_rawTargetImage = VK_NULL_HANDLE;
    VkDeviceMemory m_rawTargetMemory = VK_NULL_HANDLE;
    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;
    // HDR10 output (runtime/hdr_output.h): active while the swapchain is
    // ST.2084. m_hdr10Requested: the swapchain was asked for it, which a change
    // of wantsHdr10() recreates; m_hdrStatus: why it is inactive.
    HdrOutput m_hdrOutput;
    std::unique_ptr<xr::Session> m_xr;
    xr::Resolve m_xrResolve;
    // The UI layer's pose (set by the API, taken by the frame), and its image:
    // the HUD layer drawn again over transparent black, copied to the quad.
    std::mutex m_xrUiMutex;
    xr::Session::UiLayer m_xrUiLayer;
    struct XrUiTarget {
      VkImage image = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;
      VkRenderPass pass = VK_NULL_HANDLE;
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkExtent2D extent{};
      VkImageView depth = VK_NULL_HANDLE;
    } m_xrUi;
    bool m_xrRecorded = false, m_xrDriverSeen = false;
    float m_xrUnitsPerMeter = 0; // set by a host module; 0: rtx.native.xr.unitsPerMeter
    bool m_swapchainColorSpace = false, m_hdr10Requested = false, m_swapchainHdr10 = false;
    std::string m_hdrStatus;
    VkExtent2D m_swapchainExtent = {};
    std::vector<VkImage> m_swapchainImages;
    // XR's offscreen target (xr_target.cpp): with it, m_swapchainImages and
    // m_swapchainExtent are its images; the window's are kept here.
    std::vector<VkImage> m_xrTargetImages, m_windowImages;
    std::vector<VkDeviceMemory> m_xrTargetMemory;
    VkExtent2D m_windowExtent = {}, m_xrTargetWanted = {};
    scene::StereoTangents m_xrUnion; // the latest valid center view's (xrPrepareFrame)
    bool m_xrUnionKnown = false;
    std::vector<VkImageView> m_imageViews;
    std::vector<VkFramebuffer> m_framebuffers;
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    VkRenderPass m_overlayPass = VK_NULL_HANDLE;
    VkRenderPass m_resumePass = VK_NULL_HANDLE; // loads colour and depth (halo outlines)
    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> m_commandBuffers;
    struct FrameSync {
      VkSemaphore imageAvailable = VK_NULL_HANDLE;
      VkSemaphore generatedAvailable[FrameGeneration::maxGenerated] = {}; // frame generation's images
      VkFence presented = VK_NULL_HANDLE; // signalled when the frame's GPU work is done (the presenter waits for it)
      VkFence fence = VK_NULL_HANDLE;
      std::shared_ptr<FrameSnapshot> snapshot;
    } m_frames[gpuFrameCount];
    uint32_t m_frameIndex = 0, m_frameCount = gpuFrameCount;
    // GPU pass timers: render-owned recorder; the setting is copied at Present
    // setup (applySettings) for the render thread.
    gpu::GpuTimers m_gpuTimers;
    void logStall();
    bool m_stalled = false; // the frame fence timed out, reported
    // Frame latency statistics (Diagnostics' Latency panel, timings.txt): host
    // times at the low latency markers' points (latencyMarker, latencySleep)
    // and the GPU's start and end of each frame (m_frameStamps, recordFrame).
    latency::Recorder m_latencyRecorder;
    latency::FrameStamps m_frameStamps;
    bool m_gpuTimersEnabled = false;
    uint64_t m_recordedFrames = 0;
    // Presentation may still consume a semaphore after the submission fence
    // signals.
    std::vector<VkSemaphore> m_renderFinished;
  };
} // namespace remix
