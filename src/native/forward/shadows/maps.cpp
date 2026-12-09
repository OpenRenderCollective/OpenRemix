#include "forward/shadows/maps.h"
#include <algorithm>

namespace remix::forward::shadows {
  void copyDepthLayers(VkCommandBuffer command, VkImage source, uint32_t sourceLayer, VkImage destination,
                       uint32_t destinationLayer, uint32_t count, uint32_t resolution) {
    VkImageMemoryBarrier barriers[2] = {
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = source,
         .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, sourceLayer, count}},
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, // overwritten whole
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = destination,
         .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, destinationLayer, count}}};
    constexpr VkPipelineStageFlags attachments =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    vkCmdPipelineBarrier(command,
                         attachments | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    const VkImageCopy region{.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, sourceLayer, count},
                             .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, destinationLayer, count},
                             .extent = {resolution, resolution, 1}};
    vkCmdCopyImage(command, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask =
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         attachments | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2,
                         barriers);
  }
  Maps::~Maps() {
    for (auto target : m_targets)
      vkDestroyFramebuffer(m_device, target, nullptr);
    for (auto view : m_views)
      vkDestroyImageView(m_device, view, nullptr);
  }
  void Maps::initialize(VkPhysicalDevice physical, VkDevice device, VkRenderPass pass, uint32_t count,
                        uint32_t resolution, bool staticCache, VkRenderPass loadPass) {
    m_device = device;
    m_pass = pass;
    m_loadPass = staticCache ? loadPass : VK_NULL_HANDLE;
    m_count = std::min(count, maximumLights);
    m_resolution = m_count ? resolution : 1;
    m_layers = std::max(m_count, 1u) * faces;
    const VkExtent2D extent{m_resolution, m_resolution};
    const auto usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    for (auto *image : {&m_static, &m_dynamic, &m_settled}) {
      if (image == &m_static && !staticCache) continue;
      if (image == &m_settled && !m_loadPass) continue;
      (image == &m_static ? m_staticTargets : image == &m_dynamic ? m_dynamicTargets : m_settledTargets) =
          uint32_t(m_targets.size());
      image->create(physical, device, extent, VK_FORMAT_D32_SFLOAT, usage, VK_SAMPLE_COUNT_1_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, m_layers);
      for (uint32_t layer = 0; layer < m_layers; ++layer) {
        const VkImageViewCreateInfo viewInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                             .image = image->handle,
                                             .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                             .format = VK_FORMAT_D32_SFLOAT,
                                             .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1}};
        VkImageView view;
        check(vkCreateImageView(device, &viewInfo, nullptr, &view));
        m_views.push_back(view);
        const VkFramebufferCreateInfo targetInfo{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                 .renderPass = pass,
                                                 .attachmentCount = 1,
                                                 .pAttachments = &view,
                                                 .width = m_resolution,
                                                 .height = m_resolution,
                                                 .layers = 1};
        VkFramebuffer target;
        check(vkCreateFramebuffer(device, &targetInfo, nullptr, &target));
        m_targets.push_back(target);
      }
    }
  }
  void Maps::initializeLayouts(VkCommandBuffer command) {
    for (const auto *image : {&m_static, &m_dynamic, &m_settled}) {
      if (!image->handle) continue;
      VkImageMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image->handle,
                                   .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, m_layers}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &barrier);
      const VkClearDepthStencilValue clear{1, 0};
      vkCmdClearDepthStencilImage(command, image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
                                  &barrier.subresourceRange);
      barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      barrier.oldLayout = barrier.newLayout;
      barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &barrier);
    }
    m_initialized = true;
  }
  void Maps::record(VkCommandBuffer command, const Selection &selection, const Draw &draw,
                    std::span<const bool> movingDirty, std::span<const bool> settledDirty) {
    if (!m_initialized)
      initializeLayouts(command);
    const VkExtent2D extent{m_resolution, m_resolution};
    const VkViewport viewport{0, 0, float(m_resolution), float(m_resolution), 0, 1};
    const VkRect2D scissor{{0, 0}, extent};
    const VkClearValue clear{.depthStencil = {1, 0}};
    const auto pass = [&](uint32_t base, uint32_t slot, Layer layer, bool load) {
      for (uint32_t face = 0; face < faces; ++face) {
        const VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                          .renderPass = load ? m_loadPass : m_pass,
                                          .framebuffer = m_targets[base + slot * faces + face],
                                          .renderArea = {{0, 0}, extent},
                                          .clearValueCount = 1,
                                          .pClearValues = &clear};
        vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(command, 0, 1, &viewport);
        vkCmdSetScissor(command, 0, 1, &scissor);
        draw(slot, face, layer);
        vkCmdEndRenderPass(command);
      }
    };
    for (uint32_t slot = 0; slot < m_count; ++slot) {
      if (!selection.active[slot])
        continue;
      if (m_static.handle && selection.dirty[slot]) pass(m_staticTargets, slot, Layer::Static, false);
      if (m_settled.handle && slot < settledDirty.size() && settledDirty[slot])
        pass(m_settledTargets, slot, Layer::Settled, false);
      if (slot < movingDirty.size() && !movingDirty[slot]) continue;
      if (m_settled.handle) {
        copyDepthLayers(command, m_settled.handle, slot * faces, m_dynamic.handle, slot * faces, faces,
                        m_resolution);
        pass(m_dynamicTargets, slot, Layer::Moving, true);
      } else {
        pass(m_dynamicTargets, slot, Layer::Moving, false);
      }
    }
  }
} // namespace remix::forward::shadows
