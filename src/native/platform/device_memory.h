#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vulkan/vulkan.h>

// Device memory for what cannot do without. Other programs share the card: when
// it is full, a buffer or an image in system memory is slow, but the frame it
// belongs to is drawn, where a refusal would end rendering for good.
namespace remix::platform {
  // vkAllocateMemory, but that a refusal of device-local memory is met here
  // when REMIX_TEST_VIDEO_MEMORY's MiB have been given out (for testing).
  inline VkResult allocateMemory(VkDevice device, const VkMemoryAllocateInfo &info, bool local, VkDeviceMemory *out) {
    static const VkDeviceSize most = [] {
      const char *v = std::getenv("REMIX_TEST_VIDEO_MEMORY");
      return v && *v ? VkDeviceSize(std::strtoull(v, nullptr, 10)) << 20 : ~VkDeviceSize(0);
    }();
    static std::atomic<VkDeviceSize> given{0};
    if (local && most != ~VkDeviceSize(0) && given.fetch_add(info.allocationSize) + info.allocationSize > most)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return vkAllocateMemory(device, &info, nullptr, out);
  }

  // The memory type to turn to when `type` is full, of those in `bits`: the
  // same but in system memory; UINT32_MAX: there is none.
  inline uint32_t systemMemoryType(const VkPhysicalDeviceMemoryProperties &memory, uint32_t bits, uint32_t type) {
    const VkMemoryPropertyFlags flags = memory.memoryTypes[type].propertyFlags;
    if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return UINT32_MAX;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
      const VkMemoryPropertyFlags other = memory.memoryTypes[i].propertyFlags;
      if ((bits >> i & 1) &&
          !(other & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) &&
          !(~other & flags & host))
        return i;
    }
    return UINT32_MAX;
  }

  inline void noteSystemMemory(VkDeviceSize bytes) {
    static std::atomic<uint64_t> count{0};
    const uint64_t n = ++count;
    if ((n & (n - 1)) == 0) // the first, second, fourth...
      std::fprintf(stderr, "[remix] video memory is full, %llu MiB go to system memory (%llu times so far)\n",
                   static_cast<unsigned long long>(bytes >> 20), static_cast<unsigned long long>(n));
  }

  // Memory of info's type, or where that is full of a like type in `bits`. The
  // type it came from in `info`.
  inline VkResult allocateMemory(VkDevice device, const VkPhysicalDeviceMemoryProperties &memory, uint32_t bits,
                                 VkMemoryAllocateInfo &info, VkDeviceMemory *out) {
    const bool local = memory.memoryTypes[info.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkResult result = allocateMemory(device, info, local, out);
    if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
      return result;
    const uint32_t other = systemMemoryType(memory, bits, info.memoryTypeIndex);
    if (other == UINT32_MAX)
      return result;
    info.memoryTypeIndex = other;
    noteSystemMemory(info.allocationSize);
    return allocateMemory(device, info, false, out);
  }
} // namespace remix::platform
