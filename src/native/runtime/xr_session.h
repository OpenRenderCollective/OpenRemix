#pragma once
// OpenXR presentation (rtx.native.xr.*, scene/stereo.h).
//
// The runtime owns the XR instance and session. Its Vulkan instance and
// device are made through XR_KHR_vulkan_enable2, so the XR runtime chooses the
// GPU. The loader (openxr_loader.dll / libopenxr_loader.so) is loaded by name
// at startup: a host's own module that links the same loader (GMXR's
// gmcl_vrmod) then shares the instance and session handles it is given
// (remix_xr_ext.h) instead of making its own.
//
// Per frame: beginFrame (xrWaitFrame paces the host to the headset, then
// xrBeginFrame and the located views) before the host's camera is applied;
// acquire before the frame is recorded; endFrame after it is submitted, with
// the poses the eyes were rendered at.
#include "scene/stereo.h"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace remix::xr {
  struct Loader;

  struct EyeTarget {
    VkExtent2D extent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::vector<VkImage> images;
  };

  struct Status {
    bool enabled = false; // asked for
    bool instance = false, session = false, running = false, focused = false;
    std::string runtime, system, error;
    VkExtent2D eye{};     // per-eye image size
    uint64_t frames = 0;  // ended with layers
    uint64_t skipped = 0; // ended without (not visible, or the frame was not recorded)
    bool driver = false;  // a host module began the latest frame (remixapi_XrBeginFrameEXT)
  };

  // REMIX_XR set (not "0") in the process's environment. On Windows the
  // operating system's block is read, not this module's C runtime copy: a host
  // with its own runtime (a JNI library) may set it just before loading this.
  bool environmentSwitch();

  class Session {
  public:
    Session();
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    // Before the Vulkan instance: loads the loader and makes the XR instance
    // and system. False (with status().error) leaves XR off.
    bool createInstance(std::string applicationName);
    bool hasInstance() const;
    // Vulkan creation through the XR runtime (XR_KHR_vulkan_enable2).
    VkResult createVulkanInstance(const VkInstanceCreateInfo &info, VkInstance &instance);
    VkPhysicalDevice physicalDevice(VkInstance instance);
    VkResult createVulkanDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo &info, VkDevice &device);
    // After the device: the session, its spaces and one swapchain per eye at
    // `renderScale` of the recommended size.
    bool createSession(VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily,
                       float renderScale);
    void destroy();

    // A host module's claim (remixapi_XrClaimSessionEXT): action sets attach
    // once per session, so a session claimed before is renewed (the session,
    // its spaces and swapchains made again on the same device) for the next.
    bool claimed() const { return m_claimed; }
    void claim() { m_claimed = true; }
    bool renewSession();

    // Session state events; once a frame, from the presenting thread.
    void pollEvents();
    bool running() const;

    // xrWaitFrame, xrBeginFrame and xrLocateViews (once per frame; again only
    // after endFrame). `driver`: called by a host module through remix_xr_ext.h,
    // which places the host's camera at the head itself.
    bool beginFrame(bool driver);
    bool frameBegun() const { return m_frameBegun; }
    bool frameDriven() const { return m_frameDriven; }
    // Whether this frame's eyes are shown (the session is visible).
    bool shouldRender() const { return m_frameBegun && m_shouldRender; }
    // The located head and eyes of the begun frame (StereoInput's poses).
    scene::StereoInput stereo(bool headLook, float unitsPerMeter, float parallaxMargin) const;
    // Recentre head look on the current head pose (yaw and position).
    void recenter() { m_recenter = true; }

    // The eyes' swapchains.
    const std::array<EyeTarget, 2> &targets() const { return m_targets; }

    // The host's UI as a quad layer (remixapi_XrSetUiLayerEXT): where, and its
    // swapchain (made for `format`'s sRGB twin, so a copy of the UI image shows
    // its colours as on the desktop, at `extent`). False: not available.
    struct UiLayer {
      bool enabled = false, headLocked = false;
      std::array<float, 7> pose{0, 0, -1, 0, 0, 0, 1};
      float width = 1;
    };
    void setUiLayer(const UiLayer &layer) { m_ui = layer; }
    // The UI image's height / width as shown (the host's canvas), when the
    // image is the frame's own size (0: the image's).
    void setUiAspect(float aspect) { m_uiAspect = aspect; }
    // The eyes' pixels per unit of view tangent (the denser axis and eye),
    // from the located views; 0 before the first.
    float pixelsPerTangent() const;
    const UiLayer &uiLayer() const { return m_ui; }
    bool uiTarget(VkFormat format, VkExtent2D extent, EyeTarget &target);
    // This frame's UI image (after acquire()); released with the eyes'.
    bool acquireUi(uint32_t &index);
    // Acquire and wait for this frame's image of each eye (before the
    // commands writing them are submitted). False: the frame shows nothing.
    bool acquire(std::array<uint32_t, 2> &index);
    // After the commands writing the acquired images are submitted (or not,
    // `rendered` false): release them and end the frame.
    void endFrame(bool rendered);

    const Status &status() const { return m_status; }

    // For a host module (remix_xr_ext.h).
    uint64_t instanceHandle() const;
    uint64_t sessionHandle() const;
    uint64_t systemId() const;
    uint64_t spaceHandle() const;
    void *getInstanceProcAddr() const;
    int64_t predictedDisplayTime() const { return m_displayTime; }
    void locatedViews(float views[2][11], float head[7]) const;
    // The instance's enabled extensions.
    const std::vector<const char *> &extensions() const { return m_extensionNames; }

  private:
    void destroySession();

    std::unique_ptr<Loader> m_xr;
    VkInstance m_vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice m_vkPhysical = VK_NULL_HANDLE;
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0;
    float m_renderScale = 1;
    bool m_claimed = false;
    Status m_status;
    bool m_frameBegun = false, m_frameDriven = false, m_shouldRender = false, m_imagesAcquired = false;
    bool m_recenter = true;
    int64_t m_displayTime = 0;
    scene::StereoPose m_reference, m_head;
    std::array<scene::StereoPose, 2> m_eyes;
    std::array<scene::StereoFov, 2> m_fov;
    std::array<EyeTarget, 2> m_targets;
    UiLayer m_ui;
    float m_uiAspect = 0;
    bool m_located = false;
    EyeTarget m_uiTarget;
    VkFormat m_uiSource = VK_FORMAT_UNDEFINED;
    bool m_uiAcquired = false;
    std::vector<std::string> m_extensions;
    std::vector<const char *> m_extensionNames;
  };
} // namespace remix::xr
