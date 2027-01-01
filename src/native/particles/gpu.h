#pragma once
#include <memory>
#include <vulkan/vulkan.h>

// What the particle renderers share (renderer.cpp, systems.cpp).
namespace remix::particles::detail {
  inline void check(VkResult result) {
    if (result != VK_SUCCESS)
      throw result;
  }
  struct Buffer {
    VkDevice device{};
    VkBuffer handle{};
    VkDeviceMemory memory{};
    void *mapped{};
    VkDeviceSize bytes{};
    ~Buffer() {
      if (mapped)
        vkUnmapMemory(device, memory);
      if (handle)
        vkDestroyBuffer(device, handle, nullptr);
      if (memory)
        vkFreeMemory(device, memory, nullptr);
    }
  };
  uint32_t memoryType(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags flags);
  std::unique_ptr<Buffer> buffer(VkPhysicalDevice physical, VkDevice device, VkDeviceSize size,
                                 VkBufferUsageFlags usage, bool host = false);
  void memoryBarrier(VkCommandBuffer command, VkPipelineStageFlags source, VkAccessFlags sourceAccess,
                     VkPipelineStageFlags target, VkAccessFlags targetAccess);
  void computeBarrier(VkCommandBuffer command);
  // Billboards without vertex input, tested against the target's depth and not
  // written to it. The fragment shader's colour is premultiplied by its alpha;
  // `premultiplied` false adds it to the picture.
  VkResult createDrawPipeline(VkDevice device, VkShaderModule vertex, VkShaderModule fragment, VkPipelineLayout layout,
                              VkRenderPass pass, bool premultiplied, VkPipeline *out);
} // namespace remix::particles::detail
