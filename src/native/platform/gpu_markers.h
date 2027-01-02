#pragma once
#include "platform/gpu_frames.h"
#include <cstdint>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

// How far the card came in a frame it does not finish: the card writes the
// number of each pass into memory the processor can read at any time, as the
// pass is started and as it has finished (VK_AMD_buffer_marker). Unlike
// timestamps, the numbers can be read after the device is lost.
namespace remix::gpu {
  // The text for a stall, without Vulkan. Numbers count from 1; 0: none yet.
  // started runs ahead of the work: the card's front end has read that far, so
  // what holds it is one of the passes after the last finished one.
  inline std::string positionText(const std::vector<std::string> &passes, uint32_t started, uint32_t finished) {
    const auto name = [&](uint32_t number) {
      return number && number <= passes.size() ? "\"" + passes[number - 1] + "\"" : std::string("none");
    };
    if (!started)
      return "the card has not begun a pass of it (it waits for something before)";
    std::string text = "last pass finished: " + name(finished) + ", last pass started: " + name(started) + " (" +
                       std::to_string(started) + " of " + std::to_string(passes.size()) + ")";
    if (started > finished + 1) {
      text += ", started in between:";
      for (uint32_t i = finished + 1; i < started; ++i)
        text += (i == finished + 1 ? " " : ", ") + name(i);
    }
    return text;
  }

  class GpuMarkers {
  public:
    GpuMarkers() = default;
    GpuMarkers(const GpuMarkers &) = delete;
    GpuMarkers &operator=(const GpuMarkers &) = delete;
    ~GpuMarkers() { shutdown(); }

    // write: null without the extension. Nothing is allocated before prepare.
    void initialize(VkPhysicalDevice physical, VkDevice device, PFN_vkCmdWriteBufferMarkerAMD write) {
      shutdown();
      m_physical = physical;
      m_device = device;
      m_write = write;
    }
    // Before the first frame with markers, then at once; false: there are none.
    bool prepare() {
      if (m_positions || !m_write)
        return m_positions != nullptr;
      if (!allocate())
        shutdown();
      return m_positions != nullptr;
    }
    // Before vkDestroyDevice, with the device idle.
    void shutdown() {
      if (m_buffer)
        vkDestroyBuffer(m_device, m_buffer, nullptr);
      if (m_memory)
        vkFreeMemory(m_device, m_memory, nullptr); // ends the mapping
      m_buffer = VK_NULL_HANDLE;
      m_memory = VK_NULL_HANDLE;
      m_positions = nullptr;
      m_write = nullptr;
      m_device = VK_NULL_HANDLE;
    }
    bool supported() const { return m_write != nullptr; }

    // The slot's frame before has finished (its fence).
    void beginFrame(uint32_t slot) { m_positions[slot] = {}; }
    void started(VkCommandBuffer command, uint32_t slot, uint32_t number) {
      m_write(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_buffer, slot * sizeof(Position), number);
    }
    void finished(VkCommandBuffer command, uint32_t slot, uint32_t number) {
      m_write(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_buffer, slot * sizeof(Position) + sizeof(uint32_t),
              number);
    }
    std::string position(uint32_t slot, const std::vector<std::string> &passes) const {
      const volatile Position &at = m_positions[slot]; // written by the card
      return positionText(passes, at.started, at.finished);
    }

  private:
    struct Position {
      uint32_t started = 0, finished = 0;
    };
    bool allocate() {
      const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = gpuFrameCount * sizeof(Position),
                                    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      if (vkCreateBuffer(m_device, &info, nullptr, &m_buffer) != VK_SUCCESS)
        return false;
      VkMemoryRequirements needs;
      vkGetBufferMemoryRequirements(m_device, m_buffer, &needs);
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(m_physical, &memory);
      constexpr VkMemoryPropertyFlags wanted =
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      uint32_t type = 0;
      while (type < memory.memoryTypeCount &&
             (!(needs.memoryTypeBits & (1u << type)) || (memory.memoryTypes[type].propertyFlags & wanted) != wanted))
        ++type;
      const VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type};
      void *mapped = nullptr;
      if (type == memory.memoryTypeCount || vkAllocateMemory(m_device, &allocation, nullptr, &m_memory) != VK_SUCCESS ||
          vkBindBufferMemory(m_device, m_buffer, m_memory, 0) != VK_SUCCESS ||
          vkMapMemory(m_device, m_memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
        return false;
      m_positions = static_cast<Position *>(mapped);
      return true;
    }
    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceMemory m_memory = VK_NULL_HANDLE;
    Position *m_positions = nullptr;
    PFN_vkCmdWriteBufferMarkerAMD m_write = nullptr;
  };
} // namespace remix::gpu
