// The host's UI as the headset's quad layer (remixapi_XrSetUiLayerEXT,
// runtime/xr_session.h): the HUD layer (UI draw lists and HUD raster draws)
// drawn a second time, over transparent black, into an image of the frame's
// colour format, then copied to the quad's swapchain image.
#include "runtime/runtime.h"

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

  bool RemixNativeRuntime::xrUiWanted() const {
    return xrActive() && m_xr->uiLayer().enabled && m_xr->shouldRender() && !m_hdrOutput.active();
  }

  void RemixNativeRuntime::xrDestroyUi() {
    auto &u = m_xrUi;
    if (!m_device)
      return;
    if (u.framebuffer)
      vkDestroyFramebuffer(m_device, u.framebuffer, nullptr);
    if (u.pass)
      vkDestroyRenderPass(m_device, u.pass, nullptr);
    if (u.view)
      vkDestroyImageView(m_device, u.view, nullptr);
    if (u.image)
      vkDestroyImage(m_device, u.image, nullptr);
    if (u.memory)
      vkFreeMemory(m_device, u.memory, nullptr);
    u = {};
  }

  void RemixNativeRuntime::xrRecordUi(VkCommandBuffer buffer) {
    auto &raster = renderer();
    auto &u = m_xrUi;
    const VkFormat format = m_swapchainFormat;
    const VkExtent2D extent = m_swapchainExtent;
    const VkImageView depth = raster.depthView();
    if (!depth)
      return;
    if (u.image && (u.format != format || u.extent.width != extent.width || u.extent.height != extent.height ||
                    u.depth != depth)) {
      // The window was resized: the old image may still be in flight.
      vkDeviceWaitIdle(m_device);
      xrDestroyUi();
    }
    try {
      if (!u.image) {
        u.format = format;
        u.extent = extent;
        u.depth = depth;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = {extent.width, extent.height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        check(vkCreateImage(m_device, &image, nullptr, &u.image));
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(m_device, u.image, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = deviceLocal(m_physicalDevice, requirements.memoryTypeBits);
        check(vkAllocateMemory(m_device, &allocate, nullptr, &u.memory));
        check(vkBindImageMemory(m_device, u.image, u.memory, 0));
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = u.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(m_device, &view, nullptr, &u.view));
        // Compatible with the frame's pass (the HUD's pipelines are made for
        // it): its colour format, over the frame's depth.
        const VkAttachmentDescription attachments[] = {
            {.format = format,
             .samples = VK_SAMPLE_COUNT_1_BIT,
             .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
             .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
             .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
             .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
             .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
            {.format = raster.depthFormat(),
             .samples = VK_SAMPLE_COUNT_1_BIT,
             .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
             .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
             .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
             .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
             .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
             .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
        const VkAttachmentReference colourRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        const VkAttachmentReference depthRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                              .colorAttachmentCount = 1,
                                              .pColorAttachments = &colourRef,
                                              .pDepthStencilAttachment = &depthRef};
        const VkSubpassDependency dependencies[] = {
            {.srcSubpass = VK_SUBPASS_EXTERNAL,
             .dstSubpass = 0,
             .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
             .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
             .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
             .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT},
            {.srcSubpass = 0,
             .dstSubpass = VK_SUBPASS_EXTERNAL,
             .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
             .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT}};
        VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        pass.attachmentCount = 2;
        pass.pAttachments = attachments;
        pass.subpassCount = 1;
        pass.pSubpasses = &subpass;
        pass.dependencyCount = 2;
        pass.pDependencies = dependencies;
        check(vkCreateRenderPass(m_device, &pass, nullptr, &u.pass));
        const VkImageView views[] = {u.view, depth};
        VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer.renderPass = u.pass;
        framebuffer.attachmentCount = 2;
        framebuffer.pAttachments = views;
        framebuffer.width = extent.width;
        framebuffer.height = extent.height;
        framebuffer.layers = 1;
        check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &u.framebuffer));
      }
    } catch (VkResult result) {
      if (result == VK_ERROR_DEVICE_LOST)
        throw;
      SDL_Log("OpenRemix XR: UI layer unavailable (Vulkan %d)", int(result));
      xrDestroyUi();
      return;
    }
    xr::EyeTarget quad;
    uint32_t index = 0;
    if (!m_xr->uiTarget(format, extent, quad) || !m_xr->acquireUi(index) || index >= quad.images.size())
      return;

    // The host's canvas is the window's shape, stretched over the image.
    const VkExtent2D window = windowExtent();
    m_xr->setUiAspect(window.width ? float(window.height) / float(window.width) : 0.f);
    gpu::GpuScope scope(buffer, "OpenXR UI layer", extent);
    const VkClearValue clear[2] = {};
    const VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = u.pass,
                                      .framebuffer = u.framebuffer,
                                      .renderArea = {{0, 0}, extent},
                                      .clearValueCount = 2,
                                      .pClearValues = clear};
    vkCmdBeginRenderPass(buffer, &begin, VK_SUBPASS_CONTENTS_INLINE);
    raster.record(buffer, false, true, nullptr, {}, 3, 3);
    vkCmdEndRenderPass(buffer);

    // The quad's image comes and goes in the colour attachment layout.
    const VkImage target = quad.images[index];
    imageBarrier(buffer, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {extent.width, extent.height, 1};
    vkCmdCopyImage(buffer, u.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &copy);
    imageBarrier(buffer, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
  }
} // namespace remix
