#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "runtime/external_image.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace remix::external {
  namespace {
    [[maybe_unused]] void check(VkResult result, const std::string &step) {
      if (result != VK_SUCCESS)
        throw std::runtime_error(step + " failed (Vulkan " + std::to_string(int(result)) + ")");
    }
    std::string hex(const uint8_t *bytes, size_t count) {
      std::string text;
      for (size_t i = 0; i < count; ++i) {
        char two[3];
        std::snprintf(two, sizeof(two), "%02x", bytes[i]);
        text += two;
      }
      return text;
    }
  } // namespace

  void openTexture(VkPhysicalDevice physical, VkDevice device, const Texture &texture, Image &out) {
#if defined(_WIN32)
    constexpr auto handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    const std::string opening = std::string("opening ") + texture.name;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = handleType;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = texture.format;
    image.extent = {texture.width, texture.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    // As the host's bind flags: render target and shader resource.
    image.usage = texture.usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    {
      VkPhysicalDeviceExternalImageFormatInfo handle{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
      handle.handleType = handleType;
      VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &handle};
      query.format = image.format;
      query.type = image.imageType;
      query.tiling = image.tiling;
      query.usage = image.usage;
      VkExternalImageFormatProperties support{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
      VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &support};
      if (vkGetPhysicalDeviceImageFormatProperties2(physical, &query, &properties) != VK_SUCCESS ||
          !(support.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
        throw std::runtime_error(opening +
                                 ": the driver cannot open a shared Direct3D texture of this format (VkFormat " +
                                 std::to_string(int(texture.format)) + ")");
      const auto &most = properties.imageFormatProperties.maxExtent;
      if (texture.width > most.width || texture.height > most.height)
        throw std::runtime_error(opening + ": it is larger than the driver allows");
    }
    check(vkCreateImage(device, &image, nullptr, &out.image), opening + ": the image");
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device, out.image, &need);
    uint32_t bits = need.memoryTypeBits;
    const auto properties = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
        vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandlePropertiesKHR"));
    VkMemoryWin32HandlePropertiesKHR allowed{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    // A driver may not answer for a handle it can open: then the image's types.
    if (properties && properties(device, handleType, texture.handle, &allowed) == VK_SUCCESS &&
        (bits & allowed.memoryTypeBits))
      bits &= allowed.memoryTypeBits;
    uint32_t type = 0;
    while (type < 32 && !(bits & (1u << type)))
      ++type;
    if (type == 32)
      throw std::runtime_error(opening + ": no memory type");
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = out.image;
    VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated};
    import.handleType = handleType;
    import.handle = texture.handle;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    allocate.allocationSize = need.size;
    allocate.memoryTypeIndex = type;
    check(vkAllocateMemory(device, &allocate, nullptr, &out.memory),
          opening + " (is it a shared NT handle of the right format and size, from the same card?)");
    check(vkBindImageMemory(device, out.image, out.memory, 0), opening + ": binding its memory");
#else
    (void)physical, (void)device, (void)texture, (void)out;
    throw std::runtime_error("Direct3D 11 textures need Windows");
#endif
  }

  void openFence(VkDevice device, void *handle, VkSemaphore &out) {
#if defined(_WIN32)
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    const VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    check(vkCreateSemaphore(device, &create, nullptr, &out), "making the fence's semaphore");
    const auto importFence = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
        vkGetDeviceProcAddr(device, "vkImportSemaphoreWin32HandleKHR"));
    if (!importFence)
      throw std::runtime_error("the driver cannot open a shared fence");
    VkImportSemaphoreWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    import.semaphore = out;
    // (Direct3D 11's fences too: the D3D11_FENCE bit is another name for it.)
    import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    import.handle = handle;
    check(importFence(device, &import), "opening the shared fence");
#else
    (void)device, (void)handle, (void)out;
    throw std::runtime_error("Direct3D 11 fences need Windows");
#endif
  }

  void destroy(VkDevice device, Image &image) {
    if (image.image)
      vkDestroyImage(device, image.image, nullptr);
    if (image.memory)
      vkFreeMemory(device, image.memory, nullptr);
    image = {};
  }

  Card card(VkPhysicalDevice device) {
    VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
    vkGetPhysicalDeviceProperties2(device, &properties);
    Card out;
    if (identity.deviceLUIDValid)
      std::copy_n(identity.deviceLUID, 8, out.luid);
    std::copy_n(identity.deviceUUID, 16, out.uuid);
    return out;
  }

  std::string otherCard(VkPhysicalDevice device, const uint8_t *luid) {
    Card host;
    std::copy_n(luid, 8, host.luid);
    const Card own = card(device);
    if (!given(host.luid) || !given(own.luid) || same(host, own))
      return {};
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(device, &properties);
    return "the host draws on another graphics card (LUID " + hex(luid, 8) + ") than OpenRemix (" +
           properties.deviceName + ", " + hex(own.luid, 8) + "): pass remixapi_StartupAdapterEXT at startup";
  }
} // namespace remix::external

namespace remix {
  // What the device needs to open a host's textures and fences, added to its
  // extensions. An empty answer: supported (the caller enables timeline
  // semaphores), else why not.
  std::string RemixNativeRuntime::enableExternalImages(VkPhysicalDevice device,
                                                       std::vector<const char *> &extensions) const {
#if defined(_WIN32)
    if (!m_traceSupported)
      return "the device cannot run the path tracer";
    if (m_instanceApiVersion < VK_API_VERSION_1_2)
      return "it needs Vulkan 1.2";
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceFeatures2 available{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &timeline};
    vkGetPhysicalDeviceFeatures2(device, &available);
    if (!timeline.timelineSemaphore)
      return "the driver has no timeline semaphores";
    const char *needed[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    for (const char *extension : needed)
      if (!supportsDeviceExtension(device, extension))
        return std::string("the driver lacks ") + extension;
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkPhysicalDeviceExternalSemaphoreInfo fence{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &type};
    fence.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    VkExternalSemaphoreProperties support{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(device, &fence, &support);
    if (!(support.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
      return "the driver cannot open a Direct3D fence";
    for (const char *extension : needed)
      if (std::none_of(extensions.begin(), extensions.end(),
                       [&](const char *p) { return std::strcmp(p, extension) == 0; }))
        extensions.push_back(extension);
    return {};
#else
    (void)device, (void)extensions;
    return "sharing textures with the host needs Windows (Direct3D 11)";
#endif
  }
} // namespace remix
