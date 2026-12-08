// OpenXR per frame (runtime/xr_session.h, runtime/xr_resolve.h, scene/stereo.h).
#include "runtime/runtime.h"

#include <algorithm>
#include <cmath>

namespace remix {
  remixapi_ErrorCode RemixNativeRuntime::xrHandles(remixapi_XrHandlesEXT &handles) const {
    if (!xrActive())
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    handles.instance = m_xr->instanceHandle();
    handles.session = m_xr->sessionHandle();
    handles.systemId = m_xr->systemId();
    handles.space = m_xr->spaceHandle();
    handles.getInstanceProcAddr = m_xr->getInstanceProcAddr();
    handles.eyeWidth = m_xr->status().eye.width;
    handles.eyeHeight = m_xr->status().eye.height;
    handles.extensionCount = uint32_t(m_xr->extensions().size());
    handles.extensions = m_xr->extensions().data();
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::xrClaimSession(bool &renewed) {
    renewed = false;
    if (!xrActive())
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    if (!m_xr->claimed()) {
      m_xr->claim();
      return REMIXAPI_ERROR_CODE_SUCCESS;
    }
    // A previous claimant attached its action sets to this session: a new
    // session (and swapchains) for the next. The eyes' images go with it.
    finishDeferredPresent();
    std::lock_guard lock(m_queueMutex);
    const VkResult idle = vkDeviceWaitIdle(m_device);
    if (idle != VK_SUCCESS)
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    m_xrResolve.destroy();
    m_xrRecorded = false;
    if (!m_xr->renewSession())
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE; // XR stays off (the module holds the instance)
    m_xr->claim();
    renewed = true;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::xrBeginFrame(remixapi_XrFrameEXT &frame) {
    if (!xrActive())
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    // From now on the host's camera is at the head: head look stays off.
    m_xrDriverSeen = true;
    m_xr->pollEvents();
    m_xr->beginFrame(true);
    frame.displayTime = m_xr->predictedDisplayTime();
    frame.shouldRender = m_xr->shouldRender() ? 1u : 0u;
    m_xr->locatedViews(frame.views, frame.head);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  void RemixNativeRuntime::xrSetUiLayer(const remixapi_XrUiLayerEXT &layer) {
    std::lock_guard lock(m_xrUiMutex);
    m_xrUiLayer.enabled = layer.enabled != 0;
    m_xrUiLayer.headLocked = layer.headLocked != 0;
    std::copy_n(layer.pose, 7, m_xrUiLayer.pose.begin());
    m_xrUiLayer.width = layer.width;
  }

  void RemixNativeRuntime::xrWaitFrame() {
    m_xrRecorded = false;
    if (xrActive()) {
      std::lock_guard lock(m_xrUiMutex);
      m_xr->setUiLayer(m_xrUiLayer);
    }
    if (!xrActive() || m_xr->frameBegun())
      return; // a host module began this frame
    m_xr->pollEvents();
    m_xr->beginFrame(false);
  }

  void RemixNativeRuntime::xrPrepareFrame() {
    if (!xrActive())
      return;
    const auto &settings = m_profiles.current().xr;
    const float units = m_xrUnitsPerMeter > 0 ? m_xrUnitsPerMeter : settings.unitsPerMeter;
    auto input = m_xr->stereo(settings.headLook && !m_xrDriverSeen, units, settings.parallaxMargin);
    input.separateEyes = xrSeparateEyes();
    m_raster.applyStereoCamera(input);
    if (m_raster.stereoCameras().valid) {
      const auto &stereo = m_raster.stereoCameras();
      m_xrUnion = stereo.center;
      if (xrEyeSizedTarget()) {
        // The frame's target is an eye's: the larger eye's field of view. By
        // the chosen backend, not the renderer in place: Forward+ is made again
        // for a new size, and Raster draws meanwhile.
        float width = 0, height = 0;
        for (const auto &t : stereo.eyeTangents) {
          width = std::max(width, std::abs(t.right - t.left));
          height = std::max(height, std::abs(t.up - t.down));
        }
        m_xrUnion = {-width / 2, width / 2, height / 2, -height / 2};
      }
      m_xrUnionKnown = true;
    }
    // The eyes' own camera rays, traced with this frame (pathtrace/xr_eyes.cpp).
    if (m_pathTracer && settings.eyeTrace && xrResolving()) {
      PathTracer::XrEyes eyes;
      const auto &stereo = m_raster.stereoCameras();
      const auto &targets = m_xr->targets();
      eyes.active = true;
      eyes.width = std::max(targets[0].extent.width, targets[1].extent.width);
      eyes.height = std::max(targets[0].extent.height, targets[1].extent.height);
      for (int eye = 0; eye < 2; ++eye) {
        const auto inverse = scene::inverse(stereo.eyeCameras[eye]);
        std::copy(inverse.begin(), inverse.end(), eyes.worldFromClip[eye]);
        std::copy_n(stereo.eyePositions[eye].begin(), 3, eyes.position[eye]);
      }
      m_pathTracer->setXrEyes(eyes);
    }
  }

  bool RemixNativeRuntime::xrResolving() const {
    // The resolve copies the target (transfer source; the mirror also blits
    // into it).
    return xrActive() && m_xr->shouldRender() && m_raster.stereoCameras().valid && !m_loading && !m_headless &&
           !m_hdrOutput.active() && m_screenshotSupported;
  }

  void RemixNativeRuntime::xrRecord(VkCommandBuffer buffer, VkImage target, VkImageLayout layout) {
    auto &raster = renderer();
    const auto &stereo = raster.stereoCameras();
    if (!stereo.valid)
      return;
    // Forward+, each eye on its own: the second eye drawn now, then both eyes'
    // images as they are (runtime/xr_eyes.cpp).
    if (raster.stereoEye() == 0 && xrSeparateEyes()) {
      const VkImage second = xrRecordSecondEye(buffer);
      if (second) {
        std::array<uint32_t, 2> images{};
        if (!m_xr->acquire(images))
          return;
        try {
          if (!m_xrResolve.matches(m_swapchainFormat, m_swapchainExtent))
            m_xrResolve.create(m_physicalDevice, m_device, m_xr->targets(), gpuFrameCount, m_swapchainFormat,
                               m_swapchainExtent);
        } catch (VkResult result) {
          if (result == VK_ERROR_DEVICE_LOST)
            throw;
          SDL_Log("OpenRemix XR: eye resolve unavailable (Vulkan %d)", int(result));
          return;
        }
        gpu::GpuScope scope(buffer, "OpenXR eyes", m_xr->status().eye);
        m_xrResolve.recordViews(buffer, m_frameIndex, {target, second}, layout, {}, images);
        m_xrRecorded = true;
        return;
      }
    }
    // The scene's depth as the composite wrote it (soft overlays' copy).
    raster.requestSceneDepth();
    if (!raster.sceneDepth().imageView)
      raster.captureSceneDepth(buffer);
    const auto depth = raster.sceneDepth();
    if (!depth.imageView)
      return;
    std::array<uint32_t, 2> images{};
    if (!m_xr->acquire(images))
      return;
    try {
      if (!m_xrResolve.matches(m_swapchainFormat, m_swapchainExtent))
        m_xrResolve.create(m_physicalDevice, m_device, m_xr->targets(), gpuFrameCount, m_swapchainFormat,
                           m_swapchainExtent);
    } catch (VkResult result) {
      if (result == VK_ERROR_DEVICE_LOST)
        throw;
      SDL_Log("OpenRemix XR: eye resolve unavailable (Vulkan %d)", int(result));
      return;
    }
    const auto &settings = m_profiles.current().xr;
    xr::ResolveParams params;
    params.centerCamera = raster.camera(REMIXAPI_CAMERA_TYPE_WORLD);
    params.eyes = stereo.eyeCameras;
    params.eyePositions = stereo.eyePositions;
    // The depth attachment holds a + b / w of the world camera (as the host
    // passes' soft overlays take it): a perspective projection's clip z is
    // affine in clip w.
    {
      const auto &p = params.centerCamera;
      const float zRow[3] = {p[2], p[6], p[10]}, wRow[3] = {p[3], p[7], p[11]};
      const float ww = wRow[0] * wRow[0] + wRow[1] * wRow[1] + wRow[2] * wRow[2];
      if (ww > 1e-20f) {
        params.depthTerms[0] = (zRow[0] * wRow[0] + zRow[1] * wRow[1] + zRow[2] * wRow[2]) / ww;
        params.depthTerms[1] = p[14] - params.depthTerms[0] * p[15];
      }
      if (!std::isfinite(params.depthTerms[0]) || !std::isfinite(params.depthTerms[1]) || params.depthTerms[1] == 0)
        return;
    }
    const float units = m_xrUnitsPerMeter > 0 ? m_xrUnitsPerMeter : settings.unitsPerMeter;
    params.nearDistance = .08f * units; // nothing drawn nearer the eye
    params.tolerance = settings.depthTolerance;
    params.mode = settings.mirror;
    params.mirror = settings.mirror != 0 && m_snapshotSupported;
    if (m_pathTracer) {
      const auto trace = m_pathTracer->xrEyeTrace();
      params.eyeTexels = {trace.eyes[0], trace.eyes[1]};
      params.calibration = m_fragmentAtomics ? trace.calibration : 0;
      params.stride = trace.stride;
      params.slot = trace.slot;
    }
    gpu::GpuScope scope(buffer, "OpenXR eye resolve", m_xr->status().eye);
    m_xrResolve.record(buffer, m_frameIndex, target, layout, depth, images, params);
    m_xrRecorded = true;
  }

  void RemixNativeRuntime::xrEndFrame() {
    // Every begun frame ends at its Present, shown or not (a host module's
    // too: its begin and this Present are one game frame).
    if (m_xr && m_xr->frameBegun())
      m_xr->endFrame(m_xrRecorded);
    m_xrRecorded = false;
  }
} // namespace remix
