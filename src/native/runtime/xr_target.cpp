// The frame's target in XR (rtx.native.xr.resolution): the center view is
// rendered at the headset's pixel density, not the desktop window's size.
//
// Each window swapchain image gets an offscreen twin of the XR size; the
// frame's passes draw into the twin (m_swapchainImages, m_swapchainExtent)
// as they would into the swapchain image, and it is blitted (fitted, letter
// boxed) into the window's image just before Present, as the desktop mirror.
#include "runtime/runtime.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace remix {
  namespace {
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    uint32_t deviceLocal(VkPhysicalDevice physical, uint32_t bits) {
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(physical, &memory);
      for (uint32_t type = 0; type < memory.memoryTypeCount; ++type)
        if ((bits & (1u << type)) && (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
          return type;
      throw VK_ERROR_FEATURE_NOT_PRESENT;
    }
    void imageBarrier(VkCommandBuffer command, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                      VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
      const VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .srcAccessMask = src,
                                   .dstAccessMask = dst,
                                   .oldLayout = from,
                                   .newLayout = to,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
  } // namespace

  VkExtent2D RemixNativeRuntime::xrTargetExtent() const {
    const float scale = m_profiles.current().xr.resolution;
    if (m_headless || !xrActive() || !(scale > 0))
      return {};
    // The union of the eyes' fields of view (the latest composed: frames
    // without a world camera keep the size) at the eyes' pixels per tangent.
    float density = m_xr->pixelsPerTangent() * scale;
    if (!m_xrUnionKnown || !(density > 0))
      return {};
    // The frame's resources grow by about 1.3 KB per target pixel (path
    // tracing with ray reconstruction, the sky, volumetrics: 12 GB RTX 5070,
    // 2.2 MP 5.3 GB, 5 MP 8.9 GB); out of memory mid-frame, the device is lost.
    // Kept within the GPU's memory less a reserve (the scene, the XR runtime's
    // compositor, other applications).
    const auto &c = m_xrUnion;
    {
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memory);
      VkDeviceSize heap = 0;
      for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
          heap = std::max(heap, memory.memoryHeaps[i].size);
      constexpr double reserve = 6.5 * 1024 * 1024 * 1024, bytesPerPixel = 1300;
      const double budget = std::max(1.5e6, (double(heap) - reserve) / bytesPerPixel);
      const double pixels = double(density) * density * std::abs(c.right - c.left) * std::abs(c.up - c.down);
      if (heap && pixels > budget) {
        density *= float(std::sqrt(budget / pixels));
        static float logged = 0;
        if (std::abs(logged - scale) > 1e-3f) {
          logged = scale;
          SDL_Log("OpenRemix XR: center view capped to %.1f MP by GPU memory (%.1f GB)", budget / 1e6,
                  double(heap) / (1024.0 * 1024 * 1024));
        }
      }
    }
    const auto size = [&](float tangents) {
      const float pixels = density * std::abs(tangents);
      if (!std::isfinite(pixels))
        return 0u;
      return std::clamp(uint32_t(std::lround(pixels / 16)) * 16u, 64u, 8192u);
    };
    return {size(c.right - c.left), size(c.up - c.down)};
  }

  bool RemixNativeRuntime::xrTargetStale() const {
    if (m_headless || m_sharedImage)
      return false;
    const auto wanted = xrTargetExtent();
    const auto &had = m_xrTargetWanted;
    if (!wanted.width != !had.width)
      return true;
    // Small changes (the union moves with the interpupillary distance) keep
    // the target: every new size rebuilds the tracer's resources.
    return std::abs(int(wanted.width) - int(had.width)) > 64 || std::abs(int(wanted.height) - int(had.height)) > 64;
  }

  bool RemixNativeRuntime::createXrTarget(VkExtent2D extent) {
    try {
      const auto count = m_swapchainImages.size();
      m_xrTargetImages.assign(count, VK_NULL_HANDLE);
      m_xrTargetMemory.assign(count, VK_NULL_HANDLE);
      for (size_t i = 0; i < count; ++i) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = m_swapchainFormat;
        image.extent = {extent.width, extent.height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        check(vkCreateImage(m_device, &image, nullptr, &m_xrTargetImages[i]));
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(m_device, m_xrTargetImages[i], &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = deviceLocal(m_physicalDevice, requirements.memoryTypeBits);
        check(vkAllocateMemory(m_device, &allocate, nullptr, &m_xrTargetMemory[i]));
        check(vkBindImageMemory(m_device, m_xrTargetImages[i], m_xrTargetMemory[i], 0));
      }
    } catch (VkResult result) {
      SDL_Log("OpenRemix XR: %ux%u target unavailable (Vulkan %d); the window's size is used", extent.width,
              extent.height, int(result));
      destroyXrTarget();
      return false;
    }
    m_windowImages = m_swapchainImages;
    m_windowExtent = m_swapchainExtent;
    m_swapchainImages = m_xrTargetImages;
    m_swapchainExtent = extent;
    SDL_Log("OpenRemix XR: center view %ux%u (window %ux%u)", extent.width, extent.height, m_windowExtent.width,
            m_windowExtent.height);
    return true;
  }

  void RemixNativeRuntime::destroyXrTarget() {
    for (auto image : m_xrTargetImages)
      if (image)
        vkDestroyImage(m_device, image, nullptr);
    for (auto memory : m_xrTargetMemory)
      if (memory)
        vkFreeMemory(m_device, memory, nullptr);
    m_xrTargetImages.clear();
    m_xrTargetMemory.clear();
    m_windowImages.clear();
    m_windowExtent = {};
  }

  void RemixNativeRuntime::xrBlitToWindow(VkCommandBuffer buffer, uint32_t imageIndex) {
    if (m_windowImages.empty() || imageIndex >= m_windowImages.size())
      return;
    const VkImage source = m_swapchainImages[imageIndex], window = m_windowImages[imageIndex];
    const auto from = m_swapchainExtent, to = m_windowExtent;
    gpu::GpuScope scope(buffer, "OpenXR desktop mirror", to);
    // The frame leaves its target in the present layout; the window's image
    // is acquired (its semaphore waits at the transfer stage).
    imageBarrier(buffer, source, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    imageBarrier(buffer, window, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(buffer, window, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    imageBarrier(buffer, window, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT);
    // Fitted, as the eyes see it (the center view's pixels are square).
    const float fit = std::min(float(to.width) / float(from.width), float(to.height) / float(from.height));
    const int32_t w = std::max(1, int32_t(std::lround(from.width * fit)));
    const int32_t h = std::max(1, int32_t(std::lround(from.height * fit)));
    const int32_t x = (int32_t(to.width) - w) / 2, y = (int32_t(to.height) - h) / 2;
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(from.width), int32_t(from.height), 1};
    blit.dstOffsets[0] = {x, y, 0};
    blit.dstOffsets[1] = {x + w, y + h, 1};
    vkCmdBlitImage(buffer, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, window, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &blit, VK_FILTER_LINEAR);
    imageBarrier(buffer, window, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    imageBarrier(buffer, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  }
} // namespace remix
