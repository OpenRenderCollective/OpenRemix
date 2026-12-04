#include "runtime/xr_session.h"

#include <SDL3/SDL.h>

#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace remix::xr {
#define XR_FUNCTIONS(X)                                                                                                \
  X(xrEnumerateInstanceExtensionProperties)                                                                            \
  X(xrCreateInstance)                                                                                                  \
  X(xrDestroyInstance)                                                                                                 \
  X(xrGetInstanceProperties)                                                                                           \
  X(xrGetSystem)                                                                                                       \
  X(xrGetSystemProperties)                                                                                             \
  X(xrEnumerateViewConfigurationViews)                                                                                 \
  X(xrEnumerateEnvironmentBlendModes)                                                                                  \
  X(xrCreateSession)                                                                                                   \
  X(xrDestroySession)                                                                                                  \
  X(xrBeginSession)                                                                                                    \
  X(xrEndSession)                                                                                                      \
  X(xrPollEvent)                                                                                                       \
  X(xrCreateReferenceSpace)                                                                                            \
  X(xrDestroySpace)                                                                                                    \
  X(xrLocateSpace)                                                                                                     \
  X(xrLocateViews)                                                                                                     \
  X(xrWaitFrame)                                                                                                       \
  X(xrBeginFrame)                                                                                                      \
  X(xrEndFrame)                                                                                                        \
  X(xrEnumerateSwapchainFormats)                                                                                       \
  X(xrCreateSwapchain)                                                                                                 \
  X(xrDestroySwapchain)                                                                                                \
  X(xrEnumerateSwapchainImages)                                                                                        \
  X(xrAcquireSwapchainImage)                                                                                           \
  X(xrWaitSwapchainImage)                                                                                              \
  X(xrReleaseSwapchainImage)
#define XR_VULKAN_FUNCTIONS(X)                                                                                         \
  X(xrGetVulkanGraphicsRequirements2KHR)                                                                               \
  X(xrCreateVulkanInstanceKHR)                                                                                         \
  X(xrCreateVulkanDeviceKHR)                                                                                           \
  X(xrGetVulkanGraphicsDevice2KHR)

  struct Loader {
    SDL_SharedObject *library = nullptr;
    PFN_xrGetInstanceProcAddr getProcAddr = nullptr;
#define DECLARE(name) PFN_##name name = nullptr;
    XR_FUNCTIONS(DECLARE)
    XR_VULKAN_FUNCTIONS(DECLARE)
#undef DECLARE
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;
    std::array<XrViewConfigurationView, 2> views{};
    XrEnvironmentBlendMode blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    std::array<XrSwapchain, 2> swapchains{XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrSwapchain uiSwapchain = XR_NULL_HANDLE; // the host's UI quad (Session::uiTarget)
    std::array<XrView, 2> located{};

    template <class F> bool load(const char *name, F &out) {
      out = nullptr;
      return getProcAddr(instance, name, reinterpret_cast<PFN_xrVoidFunction *>(&out)) == XR_SUCCESS && out;
    }
  };

  namespace {
    std::filesystem::path moduleDirectory() {
#if defined(_WIN32)
      HMODULE module = nullptr;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(&moduleDirectory), &module))
        return {};
      std::wstring path(32768, L'\0');
      const auto size = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
      path.resize(size);
      return std::filesystem::path(path).parent_path();
#else
      return {};
#endif
    }

    SDL_SharedObject *openLoader() {
#if defined(_WIN32)
      constexpr const char *name = "openxr_loader.dll";
#else
      constexpr const char *name = "libopenxr_loader.so.1";
#endif
      // By name first: a loader already in the process (a host module's) is
      // the one taken, so the handles it is given are its own.
      if (auto library = SDL_LoadObject(name))
        return library;
      const auto directory = moduleDirectory();
      for (const auto &candidate : {directory / name, directory.parent_path() / name})
        if (!directory.empty())
          if (auto library = SDL_LoadObject(candidate.string().c_str()))
            return library;
      return nullptr;
    }

    std::string describe(XrResult result) { return "XrResult " + std::to_string(int(result)); }

    scene::StereoPose pose(const XrPosef &p) {
      return {{p.position.x, p.position.y, p.position.z},
              {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}};
    }
  } // namespace

  bool environmentSwitch() {
#if defined(_WIN32)
    char value[16] = {};
    const DWORD length = GetEnvironmentVariableA("REMIX_XR", value, DWORD(sizeof(value)));
    return length > 0 && length < sizeof(value) && value[0] != '0';
#else
    const char *value = std::getenv("REMIX_XR");
    return value && value[0] && value[0] != '0';
#endif
  }

  Session::Session() = default;
  Session::~Session() { destroy(); }

  bool Session::hasInstance() const { return m_xr && m_xr->instance != XR_NULL_HANDLE; }

  bool Session::createInstance(std::string applicationName) {
    destroy();
    m_status = {};
    m_status.enabled = true;
    auto xr = std::make_unique<Loader>();
    xr->library = openLoader();
    if (!xr->library) {
      m_status.error = "OpenXR loader not found (openxr_loader.dll)";
      SDL_Log("OpenRemix XR: %s", m_status.error.c_str());
      return false;
    }
    xr->getProcAddr =
        reinterpret_cast<PFN_xrGetInstanceProcAddr>(SDL_LoadFunction(xr->library, "xrGetInstanceProcAddr"));
    auto fail = [&](const std::string &error) {
      m_status.error = error;
      SDL_Log("OpenRemix XR: %s", error.c_str());
      if (xr->instance && xr->xrDestroyInstance)
        xr->xrDestroyInstance(xr->instance);
      if (xr->library)
        SDL_UnloadObject(xr->library);
      return false;
    };
    if (!xr->getProcAddr)
      return fail("the OpenXR loader has no xrGetInstanceProcAddr");
    if (!xr->load("xrEnumerateInstanceExtensionProperties", xr->xrEnumerateInstanceExtensionProperties) ||
        !xr->load("xrCreateInstance", xr->xrCreateInstance))
      return fail("the OpenXR loader's global functions are missing");
    uint32_t count = 0;
    xr->xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    std::vector<XrExtensionProperties> available(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xr->xrEnumerateInstanceExtensionProperties(nullptr, count, &count, available.data());
    auto has = [&](const char *name) {
      return std::any_of(available.begin(), available.end(),
                         [&](const auto &e) { return std::strcmp(e.extensionName, name) == 0; });
    };
    if (!has(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME))
      return fail("the OpenXR runtime has no XR_KHR_vulkan_enable2");
    std::vector<const char *> extensions{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    // Input a host module (remix_xr_ext.h) may use on this instance, where the
    // runtime has it: OpenRemix itself needs none of them.
    static constexpr const char *optional[] = {
#if defined(_WIN32)
        "XR_KHR_win32_convert_performance_counter_time",
#else
        "XR_KHR_convert_timespec_time",
#endif
        "XR_EXT_hand_tracking", "XR_EXT_eye_gaze_interaction", "XR_HTCX_vive_tracker_interaction",
        "XR_VALVE_frame_controller_interaction"};
    for (const char *name : optional)
      if (has(name))
        extensions.push_back(name);
    m_extensions.assign(extensions.begin(), extensions.end());
    m_extensionNames.clear();
    for (const auto &name : m_extensions)
      m_extensionNames.push_back(name.c_str());
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    applicationName = applicationName.substr(0, XR_MAX_APPLICATION_NAME_SIZE - 1);
    std::memcpy(info.applicationInfo.applicationName, applicationName.c_str(), applicationName.size() + 1);
    std::memcpy(info.applicationInfo.engineName, "OpenRemix", 10);
    info.applicationInfo.applicationVersion = 1;
    info.applicationInfo.engineVersion = 1;
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.enabledExtensionNames = extensions.data();
    XrResult result = xr->xrCreateInstance(&info, &xr->instance);
    if (XR_FAILED(result))
      return fail("xrCreateInstance failed (" + describe(result) + "); is a headset connected and its runtime on?");
#define LOAD(name)                                                                                                     \
  if (!xr->load(#name, xr->name))                                                                                      \
    return fail("missing " #name);
    XR_FUNCTIONS(LOAD)
    XR_VULKAN_FUNCTIONS(LOAD)
#undef LOAD
    XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xr->xrGetInstanceProperties(xr->instance, &properties)))
      m_status.runtime = properties.runtimeName;
    const XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
    result = xr->xrGetSystem(xr->instance, &system, &xr->system);
    if (XR_FAILED(result))
      return fail("no headset (xrGetSystem: " + describe(result) + ")");
    XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(xr->xrGetSystemProperties(xr->instance, xr->system, &systemProperties)))
      m_status.system = systemProperties.systemName;
    uint32_t viewCount = 0;
    xr->xrEnumerateViewConfigurationViews(xr->instance, xr->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                          &viewCount, nullptr);
    if (viewCount != 2)
      return fail("the headset has no primary stereo view configuration");
    for (auto &view : xr->views)
      view = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
    xr->xrEnumerateViewConfigurationViews(xr->instance, xr->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                          &viewCount, xr->views.data());
    uint32_t blendCount = 0;
    xr->xrEnumerateEnvironmentBlendModes(xr->instance, xr->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                         &blendCount, nullptr);
    std::vector<XrEnvironmentBlendMode> blends(blendCount);
    xr->xrEnumerateEnvironmentBlendModes(xr->instance, xr->system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                         blendCount, &blendCount, blends.data());
    if (!blends.empty() && std::find(blends.begin(), blends.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == blends.end())
      xr->blend = blends.front();
    // Required before the Vulkan instance is made through the runtime.
    XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    xr->xrGetVulkanGraphicsRequirements2KHR(xr->instance, xr->system, &requirements);
    m_status.instance = true;
    SDL_Log("OpenRemix XR: %s on %s, eyes %ux%u recommended", m_status.system.c_str(), m_status.runtime.c_str(),
            xr->views[0].recommendedImageRectWidth, xr->views[0].recommendedImageRectHeight);
    m_xr = std::move(xr);
    return true;
  }

  VkResult Session::createVulkanInstance(const VkInstanceCreateInfo &info, VkInstance &instance) {
    XrVulkanInstanceCreateInfoKHR create{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    create.systemId = m_xr->system;
    create.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    create.vulkanCreateInfo = &info;
    VkResult vulkan = VK_SUCCESS;
    const XrResult result = m_xr->xrCreateVulkanInstanceKHR(m_xr->instance, &create, &instance, &vulkan);
    if (XR_FAILED(result))
      return vulkan != VK_SUCCESS ? vulkan : VK_ERROR_INITIALIZATION_FAILED;
    return vulkan;
  }

  VkPhysicalDevice Session::physicalDevice(VkInstance instance) {
    XrVulkanGraphicsDeviceGetInfoKHR info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    info.systemId = m_xr->system;
    info.vulkanInstance = instance;
    VkPhysicalDevice device = VK_NULL_HANDLE;
    if (XR_FAILED(m_xr->xrGetVulkanGraphicsDevice2KHR(m_xr->instance, &info, &device)))
      return VK_NULL_HANDLE;
    return device;
  }

  VkResult Session::createVulkanDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo &info, VkDevice &device) {
    XrVulkanDeviceCreateInfoKHR create{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    create.systemId = m_xr->system;
    create.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    create.vulkanPhysicalDevice = physical;
    create.vulkanCreateInfo = &info;
    VkResult vulkan = VK_SUCCESS;
    const XrResult result = m_xr->xrCreateVulkanDeviceKHR(m_xr->instance, &create, &device, &vulkan);
    if (XR_FAILED(result))
      return vulkan != VK_SUCCESS ? vulkan : VK_ERROR_INITIALIZATION_FAILED;
    return vulkan;
  }

  bool Session::createSession(VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily,
                              float renderScale) {
    if (!hasInstance())
      return false;
    auto &xr = *m_xr;
    m_vkInstance = instance, m_vkPhysical = physical, m_vkDevice = device;
    m_queueFamily = queueFamily, m_renderScale = renderScale;
    m_claimed = false;
    auto fail = [&](const std::string &error) {
      m_status.error = error;
      SDL_Log("OpenRemix XR: %s", error.c_str());
      return false;
    };
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = instance;
    binding.physicalDevice = physical;
    binding.device = device;
    binding.queueFamilyIndex = queueFamily;
    binding.queueIndex = 0;
    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding, 0, xr.system};
    XrResult result = xr.xrCreateSession(xr.instance, &info, &xr.session);
    if (XR_FAILED(result))
      return fail("xrCreateSession failed (" + describe(result) + ")");
    // STAGE where the runtime has one (standing, floor-relative), else LOCAL.
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.poseInReferenceSpace.orientation.w = 1;
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (XR_FAILED(xr.xrCreateReferenceSpace(xr.session, &space, &xr.space)))
      return fail("no LOCAL reference space");
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (XR_FAILED(xr.xrCreateReferenceSpace(xr.session, &space, &xr.view)))
      return fail("no VIEW reference space");
    // sRGB colour: the eyes are resolved as linear values.
    uint32_t formatCount = 0;
    xr.xrEnumerateSwapchainFormats(xr.session, 0, &formatCount, nullptr);
    std::vector<int64_t> formats(formatCount);
    xr.xrEnumerateSwapchainFormats(xr.session, formatCount, &formatCount, formats.data());
    int64_t format = 0;
    for (int64_t wanted : {int64_t(VK_FORMAT_R8G8B8A8_SRGB), int64_t(VK_FORMAT_B8G8R8A8_SRGB)})
      if (!format && std::find(formats.begin(), formats.end(), wanted) != formats.end())
        format = wanted;
    if (!format)
      return fail("the headset offers no sRGB swapchain format");
    renderScale = std::clamp(renderScale, .25f, 2.f);
    for (int eye = 0; eye < 2; ++eye) {
      const auto &view = xr.views[eye];
      XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
      create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;
      create.format = format;
      create.sampleCount = 1;
      create.width =
          std::clamp(uint32_t(std::lround(view.recommendedImageRectWidth * renderScale)), 16u, view.maxImageRectWidth);
      create.height = std::clamp(uint32_t(std::lround(view.recommendedImageRectHeight * renderScale)), 16u,
                                 view.maxImageRectHeight);
      create.faceCount = 1;
      create.arraySize = 1;
      create.mipCount = 1;
      result = xr.xrCreateSwapchain(xr.session, &create, &xr.swapchains[eye]);
      if (XR_FAILED(result))
        return fail("xrCreateSwapchain failed (" + describe(result) + ")");
      uint32_t imageCount = 0;
      xr.xrEnumerateSwapchainImages(xr.swapchains[eye], 0, &imageCount, nullptr);
      std::vector<XrSwapchainImageVulkan2KHR> images(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
      xr.xrEnumerateSwapchainImages(xr.swapchains[eye], imageCount, &imageCount,
                                    reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
      auto &target = m_targets[eye];
      target.extent = {create.width, create.height};
      target.format = VkFormat(format);
      target.images.clear();
      for (const auto &image : images)
        target.images.push_back(image.image);
    }
    m_status.eye = m_targets[0].extent;
    m_status.session = true;
    SDL_Log("OpenRemix XR: session created, eyes %ux%u", m_status.eye.width, m_status.eye.height);
    return true;
  }

  void Session::destroySession() {
    auto &xr = *m_xr;
    if (m_frameBegun)
      endFrame(false);
    for (auto &swapchain : xr.swapchains) {
      if (swapchain)
        xr.xrDestroySwapchain(swapchain);
      swapchain = XR_NULL_HANDLE;
    }
    if (xr.uiSwapchain)
      xr.xrDestroySwapchain(xr.uiSwapchain);
    xr.uiSwapchain = XR_NULL_HANDLE;
    m_uiTarget = {};
    m_uiSource = VK_FORMAT_UNDEFINED;
    m_uiAcquired = false;
    if (xr.view)
      xr.xrDestroySpace(xr.view);
    if (xr.space)
      xr.xrDestroySpace(xr.space);
    xr.view = xr.space = XR_NULL_HANDLE;
    if (xr.session) {
      if (xr.sessionRunning)
        xr.xrEndSession(xr.session);
      xr.xrDestroySession(xr.session);
    }
    xr.session = XR_NULL_HANDLE;
    xr.sessionRunning = false;
    xr.state = XR_SESSION_STATE_UNKNOWN;
    for (auto &target : m_targets)
      target = {};
    m_status.session = m_status.running = m_status.focused = false;
  }

  bool Session::renewSession() {
    if (!hasInstance() || !m_vkDevice)
      return false;
    destroySession();
    // Events of the old session would describe states this one never had.
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (m_xr->xrPollEvent(m_xr->instance, &event) == XR_SUCCESS)
      event = {XR_TYPE_EVENT_DATA_BUFFER};
    m_recenter = true;
    SDL_Log("OpenRemix XR: renewing the session for a host module");
    return createSession(m_vkInstance, m_vkPhysical, m_vkDevice, m_queueFamily, m_renderScale);
  }

  void Session::destroy() {
    if (!m_xr)
      return;
    destroySession();
    if (m_xr->instance)
      m_xr->xrDestroyInstance(m_xr->instance);
    // The loader stays loaded: a host module may hold its functions.
    m_xr.reset();
    m_status.instance = false;
  }

  void Session::pollEvents() {
    if (!m_xr || !m_xr->session)
      return;
    auto &xr = *m_xr;
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (xr.xrPollEvent(xr.instance, &event) == XR_SUCCESS) {
      if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        const auto &changed = reinterpret_cast<const XrEventDataSessionStateChanged &>(event);
        xr.state = changed.state;
        SDL_Log("OpenRemix XR: session state %d", int(xr.state));
        if (xr.state == XR_SESSION_STATE_READY && !xr.sessionRunning) {
          XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
          begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          xr.sessionRunning = XR_SUCCEEDED(xr.xrBeginSession(xr.session, &begin));
          m_recenter = true;
        } else if (xr.state == XR_SESSION_STATE_STOPPING && xr.sessionRunning) {
          if (m_frameBegun)
            endFrame(false);
          xr.xrEndSession(xr.session);
          xr.sessionRunning = false;
        }
      } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
        m_recenter = true;
      }
      event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    m_status.running = xr.sessionRunning;
    m_status.focused = xr.state == XR_SESSION_STATE_FOCUSED;
  }

  bool Session::running() const { return m_xr && m_xr->sessionRunning; }

  bool Session::beginFrame(bool driver) {
    if (!running())
      return false;
    if (m_frameBegun)
      return true; // a driver began it already this frame
    auto &xr = *m_xr;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xr.xrWaitFrame(xr.session, nullptr, &state)))
      return false;
    if (XR_FAILED(xr.xrBeginFrame(xr.session, nullptr)))
      return false;
    m_frameBegun = true;
    m_frameDriven = driver;
    m_status.driver = driver;
    m_imagesAcquired = false;
    m_displayTime = state.predictedDisplayTime;
    m_shouldRender = state.shouldRender;
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = state.predictedDisplayTime;
    locate.space = xr.space;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    uint32_t count = 0;
    for (auto &view : xr.located)
      view = {XR_TYPE_VIEW};
    if (XR_FAILED(xr.xrLocateViews(xr.session, &locate, &viewState, 2, &count, xr.located.data())) || count != 2 ||
        !(viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
      m_shouldRender = false;
      return true;
    }
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(xr.xrLocateSpace(xr.view, xr.space, state.predictedDisplayTime, &head)) &&
        (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
      m_head = pose(head.pose);
    } else {
      // Between the eyes.
      m_head = pose(xr.located[0].pose);
      for (int i = 0; i < 3; ++i)
        m_head.position[i] = (m_head.position[i] + pose(xr.located[1].pose).position[i]) / 2;
    }
    for (int eye = 0; eye < 2; ++eye) {
      m_eyes[eye] = pose(xr.located[eye].pose);
      const auto &f = xr.located[eye].fov;
      m_fov[eye] = {f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
    }
    m_located = true;
    if (m_recenter) {
      m_reference = m_head;
      m_recenter = false;
    }
    return true;
  }

  scene::StereoInput Session::stereo(bool headLook, float unitsPerMeter, float parallaxMargin) const {
    scene::StereoInput input;
    input.active = shouldRender();
    input.headLook = headLook && !m_frameDriven;
    input.unitsPerMeter = unitsPerMeter;
    input.parallaxMargin = parallaxMargin;
    input.reference = m_reference;
    input.head = m_head;
    input.eyes = m_eyes;
    input.fov = m_fov;
    return input;
  }

  bool Session::acquire(std::array<uint32_t, 2> &index) {
    if (!shouldRender() || m_imagesAcquired)
      return false;
    auto &xr = *m_xr;
    for (int eye = 0; eye < 2; ++eye) {
      XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      if (XR_FAILED(xr.xrAcquireSwapchainImage(xr.swapchains[eye], &acquire, &index[eye]))) {
        // An image acquired for the first eye is released unused.
        if (eye == 1) {
          XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
          xr.xrReleaseSwapchainImage(xr.swapchains[0], &release);
        }
        return false;
      }
      XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wait.timeout = 1000000000; // 1 s
      xr.xrWaitSwapchainImage(xr.swapchains[eye], &wait);
    }
    m_imagesAcquired = true;
    return true;
  }

  void Session::endFrame(bool rendered) {
    if (!m_frameBegun)
      return;
    auto &xr = *m_xr;
    if (m_imagesAcquired) {
      for (auto swapchain : xr.swapchains) {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr.xrReleaseSwapchainImage(swapchain, &release);
      }
    }
    const bool ui = m_uiAcquired;
    if (m_uiAcquired) {
      XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      xr.xrReleaseSwapchainImage(xr.uiSwapchain, &release);
      m_uiAcquired = false;
    }
    std::array<XrCompositionLayerProjectionView, 2> views{};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader *layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer),
                                                    reinterpret_cast<XrCompositionLayerBaseHeader *>(&quad)};
    const bool show = rendered && m_imagesAcquired && m_shouldRender;
    // The UI quad is shown with the eyes, or alone (no world view this frame).
    const bool quadShown = ui && m_shouldRender;
    if (quadShown) {
      // The UI over the world, blended by its alpha (drawn over transparent
      // black: premultiplied).
      quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      quad.space = m_ui.headLocked ? xr.view : xr.space;
      quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      quad.subImage.swapchain = xr.uiSwapchain;
      quad.subImage.imageRect = {{0, 0}, {int32_t(m_uiTarget.extent.width), int32_t(m_uiTarget.extent.height)}};
      const auto &p = m_ui.pose;
      quad.pose = {{p[3], p[4], p[5], p[6]}, {p[0], p[1], p[2]}};
      const float aspect =
          m_uiAspect > 0 ? m_uiAspect : float(m_uiTarget.extent.height) / float(m_uiTarget.extent.width);
      quad.size = {m_ui.width, m_ui.width * aspect};
    }
    if (show) {
      for (int eye = 0; eye < 2; ++eye) {
        views[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        // The poses the eyes were rendered at: the compositor reprojects
        // from them to the latest head pose.
        views[eye].pose = xr.located[eye].pose;
        views[eye].fov = xr.located[eye].fov;
        views[eye].subImage.swapchain = xr.swapchains[eye];
        views[eye].subImage.imageRect = {{0, 0},
                                         {int32_t(m_targets[eye].extent.width), int32_t(m_targets[eye].extent.height)}};
      }
      layer.space = xr.space;
      layer.viewCount = 2;
      layer.views = views.data();
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = m_displayTime;
    end.environmentBlendMode = xr.blend;
    end.layerCount = show ? (quadShown ? 2 : 1) : quadShown ? 1 : 0;
    end.layers = show ? layers : quadShown ? layers + 1 : nullptr;
    xr.xrEndFrame(xr.session, &end);
    ++(show ? m_status.frames : m_status.skipped);
    m_frameBegun = m_frameDriven = m_imagesAcquired = false;
  }

  float Session::pixelsPerTangent() const {
    if (!m_located)
      return 0;
    float density = 0;
    for (int eye = 0; eye < 2; ++eye) {
      const auto &f = m_fov[eye];
      const float wide = std::tan(f.right) - std::tan(f.left), tall = std::tan(f.up) - std::tan(f.down);
      if (wide > 0 && tall > 0)
        density = std::max({density, float(m_targets[eye].extent.width) / wide,
                            float(m_targets[eye].extent.height) / tall});
    }
    return density;
  }

  bool Session::uiTarget(VkFormat format, VkExtent2D extent, EyeTarget &target) {
    if (!m_xr || !m_xr->session)
      return false;
    auto &xr = *m_xr;
    if (xr.uiSwapchain && m_uiSource == format && m_uiTarget.extent.width == extent.width &&
        m_uiTarget.extent.height == extent.height) {
      target = m_uiTarget;
      return true;
    }
    if (m_uiAcquired)
      return false;
    if (xr.uiSwapchain)
      xr.xrDestroySwapchain(xr.uiSwapchain);
    xr.uiSwapchain = XR_NULL_HANDLE;
    m_uiTarget = {};
    m_uiSource = format;
    // The UI image's bytes are display (gamma) values: its sRGB twin shows them so.
    const VkFormat srgb = format == VK_FORMAT_B8G8R8A8_UNORM   ? VK_FORMAT_B8G8R8A8_SRGB
                          : format == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_R8G8B8A8_SRGB
                                                               : format;
    uint32_t count = 0;
    xr.xrEnumerateSwapchainFormats(xr.session, 0, &count, nullptr);
    std::vector<int64_t> formats(count);
    xr.xrEnumerateSwapchainFormats(xr.session, count, &count, formats.data());
    if (std::find(formats.begin(), formats.end(), int64_t(srgb)) == formats.end())
      return false;
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    create.format = srgb;
    create.sampleCount = 1;
    create.width = extent.width;
    create.height = extent.height;
    create.faceCount = 1;
    create.arraySize = 1;
    create.mipCount = 1;
    if (XR_FAILED(xr.xrCreateSwapchain(xr.session, &create, &xr.uiSwapchain))) {
      xr.uiSwapchain = XR_NULL_HANDLE;
      return false;
    }
    uint32_t imageCount = 0;
    xr.xrEnumerateSwapchainImages(xr.uiSwapchain, 0, &imageCount, nullptr);
    std::vector<XrSwapchainImageVulkan2KHR> images(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    xr.xrEnumerateSwapchainImages(xr.uiSwapchain, imageCount, &imageCount,
                                  reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
    m_uiTarget.extent = extent;
    m_uiTarget.format = srgb;
    for (const auto &image : images)
      m_uiTarget.images.push_back(image.image);
    SDL_Log("OpenRemix XR: UI layer %ux%u", extent.width, extent.height);
    target = m_uiTarget;
    return true;
  }

  bool Session::acquireUi(uint32_t &index) {
    // Also without the eyes (a host's menu before its world: the quad alone).
    if (!shouldRender() || m_uiAcquired || !m_xr || !m_xr->uiSwapchain)
      return false;
    auto &xr = *m_xr;
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xr.xrAcquireSwapchainImage(xr.uiSwapchain, &acquire, &index)))
      return false;
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = 1000000000; // 1 s
    xr.xrWaitSwapchainImage(xr.uiSwapchain, &wait);
    m_uiAcquired = true;
    return true;
  }

  uint64_t Session::instanceHandle() const { return m_xr ? uint64_t(m_xr->instance) : 0; }
  uint64_t Session::sessionHandle() const { return m_xr ? uint64_t(m_xr->session) : 0; }
  uint64_t Session::systemId() const { return m_xr ? uint64_t(m_xr->system) : 0; }
  uint64_t Session::spaceHandle() const { return m_xr ? uint64_t(m_xr->space) : 0; }
  void *Session::getInstanceProcAddr() const { return m_xr ? reinterpret_cast<void *>(m_xr->getProcAddr) : nullptr; }

  void Session::locatedViews(float views[2][11], float head[7]) const {
    for (int eye = 0; eye < 2; ++eye) {
      const auto &p = m_eyes[eye];
      const auto &f = m_fov[eye];
      const float values[11] = {p.position[0],
                                p.position[1],
                                p.position[2],
                                p.orientation[0],
                                p.orientation[1],
                                p.orientation[2],
                                p.orientation[3],
                                f.left,
                                f.right,
                                f.up,
                                f.down};
      std::copy(std::begin(values), std::end(values), views[eye]);
    }
    const float values[7] = {m_head.position[0],    m_head.position[1],    m_head.position[2],   m_head.orientation[0],
                             m_head.orientation[1], m_head.orientation[2], m_head.orientation[3]};
    std::copy(std::begin(values), std::end(values), head);
  }
} // namespace remix::xr
