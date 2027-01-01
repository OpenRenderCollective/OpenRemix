#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "runtime/flow_targets.h"
#include <algorithm>
#include <cstdio>
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace remix {
  namespace {
#if defined(_WIN32)
    constexpr auto handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#else
    constexpr auto handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif
    // As many as a simulation's step being written, the ones read back or
    // built, and the frames in flight hold at once.
    constexpr size_t mostSlots = 14;
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
  } // namespace

  struct FlowTargets::Slot {
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint64_t id = 0, address = 0, bytes = 0;
#if defined(_WIN32)
    // The memory's handle: Vulkan gives it out once, and importing does not
    // take it. Kept for every import, until the memory goes.
    HANDLE handle = nullptr;
#endif
    ~Slot() {
#if defined(_WIN32)
      if (handle)
        CloseHandle(handle);
#endif
      if (buffer)
        vkDestroyBuffer(device, buffer, nullptr);
      if (memory)
        vkFreeMemory(device, memory, nullptr);
    }
  };

  const char *FlowTargets::extension() {
#if defined(_WIN32)
    return "VK_KHR_external_memory_win32";
#else
    return VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
#endif
  }

  void FlowTargets::trim() {
    std::erase_if(m_slots, [](const auto &slot) { return slot.use_count() == 1; });
  }

  physics::FlowTarget FlowTargets::acquire(uint64_t bytes) {
    if (m_failed)
      return {};
    // (Held by this list alone: no volume, and no frame that traces one.)
    std::erase_if(m_slots, [&](const auto &slot) { return slot.use_count() == 1 && slot->bytes != bytes; });
    auto found = std::find_if(m_slots.begin(), m_slots.end(), [](const auto &slot) { return slot.use_count() == 1; });
    if (found == m_slots.end()) {
      if (m_slots.size() >= mostSlots)
        return {};
      try {
        auto slot = std::make_shared<Slot>();
        slot->device = m_device;
        slot->id = m_next++;
        slot->bytes = bytes;
        VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        external.handleTypes = handleType;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.pNext = &external;
        info.size = bytes;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        check(vkCreateBuffer(m_device, &info, nullptr, &slot->buffer));
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(m_device, slot->buffer, &needs);
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(m_physical, &memory);
        // (The first that is the GPU's own, as Flow takes: the two must agree.)
        uint32_t type = 0;
        while (type < memory.memoryTypeCount &&
               !((needs.memoryTypeBits >> type & 1) &&
                 (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
          ++type;
        if (type == memory.memoryTypeCount)
          throw VK_ERROR_FEATURE_NOT_PRESENT;
        VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exported.handleTypes = handleType;
        VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
        flags.pNext = &exported;
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.pNext = &flags;
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = type;
        check(vkAllocateMemory(m_device, &allocate, nullptr, &slot->memory));
        check(vkBindBufferMemory(m_device, slot->buffer, slot->memory, 0));
        const VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, slot->buffer};
        // (By name: the raster backend runs with loaders older than Vulkan 1.2.)
        const auto addressOf = reinterpret_cast<PFN_vkGetBufferDeviceAddressKHR>([&] {
          const auto core = vkGetDeviceProcAddr(m_device, "vkGetBufferDeviceAddress");
          return core ? core : vkGetDeviceProcAddr(m_device, "vkGetBufferDeviceAddressKHR");
        }());
        if (!addressOf)
          throw VK_ERROR_FEATURE_NOT_PRESENT;
        slot->address = addressOf(m_device, &address);
        m_slots.push_back(std::move(slot));
        found = std::prev(m_slots.end());
      } catch (VkResult error) {
        std::fprintf(stderr, "[remix] Flow's smoke goes through system memory: no shared buffer (Vulkan %d)\n",
                     int(error));
        m_failed = true;
        return {};
      }
    }
    Slot &slot = **found;
    physics::FlowTarget target;
    target.id = slot.id;
    target.address = slot.address;
    target.bytes = slot.bytes;
    target.owner = *found;
#if defined(_WIN32)
    // (The target's owner keeps the slot.)
    target.open = [slot = &slot](std::function<void(bool)> &) -> uint64_t {
      if (!slot->handle) {
        const auto get = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
            vkGetDeviceProcAddr(slot->device, "vkGetMemoryWin32HandleKHR"));
        VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        info.memory = slot->memory;
        info.handleType = handleType;
        if (!get || get(slot->device, &info, &slot->handle) != VK_SUCCESS)
          slot->handle = nullptr;
      }
      return uint64_t(reinterpret_cast<uintptr_t>(slot->handle));
    };
#else
    target.open = [device = m_device, memory = slot.memory](std::function<void(bool)> &after) -> uint64_t {
      int fd = -1;
      const auto get = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
      VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
      info.memory = memory;
      info.handleType = handleType;
      if (!get || get(device, &info, &fd) != VK_SUCCESS || fd <= 0)
        return 0;
      after = [fd](bool took) { // (importing takes it)
        if (!took)
          close(fd);
      };
      return uint64_t(fd);
    };
#endif
    return target;
  }
} // namespace remix
