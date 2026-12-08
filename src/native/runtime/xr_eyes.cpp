// OpenXR with Forward+: each eye rendered on its own (rtx.native.xr.forwardStereo).
//
// The frame is drawn from the first eye's camera (the world camera is that
// eye's: NativeResources::selectStereoEye), into the frame's target as usual;
// the desktop shows it. The second eye is drawn into its own colour and depth
// images here, with Forward+'s second view (forward::Renderer::selectView),
// which shares the frame's shadow maps, bake, captures, ray scene and
// exposure. The raster overlays of the frame (the host's effects, sprites, its
// sky) are recorded again for it through a clip-space correction: their
// commands were prepared with the first eye's camera. The eyes' resolve then
// draws each eye's image into its swapchain image as it is.
#include "runtime/runtime.h"

#include "forward/renderer.h"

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
  } // namespace

  bool RemixNativeRuntime::xrSeparateEyes() const {
    return xrActive() && m_forward && m_backend == config::Backend::ForwardPlus &&
           m_profiles.current().xr.forwardStereo && !m_headless;
  }

  bool RemixNativeRuntime::xrEyeSizedTarget() const {
    const auto &settings = m_profiles.current();
    return xrActive() && settings.backend == config::Backend::ForwardPlus && settings.xr.forwardStereo && !m_headless;
  }

  void RemixNativeRuntime::destroyXrSecondEye() {
    for (auto &eye : m_xrSecondEye) {
      if (eye.framebuffer)
        vkDestroyFramebuffer(m_device, eye.framebuffer, nullptr);
      for (auto view : {eye.colorView, eye.depthView})
        if (view)
          vkDestroyImageView(m_device, view, nullptr);
      for (auto image : {eye.color, eye.depth})
        if (image)
          vkDestroyImage(m_device, image, nullptr);
      for (auto memory : {eye.colorMemory, eye.depthMemory})
        if (memory)
          vkFreeMemory(m_device, memory, nullptr);
      eye = {};
    }
    m_xrSecondEyeExtent = {};
    m_xrSecondEyeFormat = VK_FORMAT_UNDEFINED;
  }

  bool RemixNativeRuntime::createXrSecondEye() {
    const auto extent = m_swapchainExtent;
    if (m_xrSecondEye[0].framebuffer && extent.width == m_xrSecondEyeExtent.width &&
        extent.height == m_xrSecondEyeExtent.height && m_swapchainFormat == m_xrSecondEyeFormat)
      return true;
    // The previous images may still be read by frames in flight.
    if (m_xrSecondEye[0].framebuffer)
      check(vkDeviceWaitIdle(m_device));
    destroyXrSecondEye();
    try {
      auto image = [&](VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, VkImage &handle,
                       VkDeviceMemory &memory, VkImageView &view) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {extent.width, extent.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        check(vkCreateImage(m_device, &info, nullptr, &handle));
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(m_device, handle, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = deviceLocal(m_physicalDevice, requirements.memoryTypeBits);
        check(vkAllocateMemory(m_device, &allocate, nullptr, &memory));
        check(vkBindImageMemory(m_device, handle, memory, 0));
        const VkImageViewCreateInfo viewInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                             .image = handle,
                                             .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                             .format = format,
                                             .subresourceRange = {aspect, 0, 1, 0, 1}};
        check(vkCreateImageView(m_device, &viewInfo, nullptr, &view));
      };
      for (auto &eye : m_xrSecondEye) {
        image(m_swapchainFormat,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
              VK_IMAGE_ASPECT_COLOR_BIT, eye.color, eye.colorMemory, eye.colorView);
        image(renderer().depthFormat(), VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
              VK_IMAGE_ASPECT_DEPTH_BIT, eye.depth, eye.depthMemory, eye.depthView);
        const VkImageView views[] = {eye.colorView, eye.depthView};
        const VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                  .renderPass = m_renderPass,
                                                  .attachmentCount = 2,
                                                  .pAttachments = views,
                                                  .width = extent.width,
                                                  .height = extent.height,
                                                  .layers = 1};
        check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &eye.framebuffer));
      }
    } catch (VkResult result) {
      if (result == VK_ERROR_DEVICE_LOST)
        throw;
      SDL_Log("OpenXR: the second eye's %ux%u images are unavailable (Vulkan %d); it is reprojected", extent.width,
              extent.height, int(result));
      destroyXrSecondEye();
      return false;
    }
    m_xrSecondEyeExtent = extent;
    m_xrSecondEyeFormat = m_swapchainFormat;
    return true;
  }

  VkImage RemixNativeRuntime::xrRecordSecondEye(VkCommandBuffer buffer) {
    auto &raster = renderer();
    if (!m_forward || raster.stereoEye() != 0 || !createXrSecondEye())
      return VK_NULL_HANDLE;
    constexpr uint32_t world = REMIXAPI_CAMERA_TYPE_WORLD, sky = REMIXAPI_CAMERA_TYPE_SKY;
    const scene::Matrix world0 = raster.camera(world), sky0 = raster.camera(sky);
    raster.selectStereoEye(1);
    if (raster.stereoEye() != 1)
      return VK_NULL_HANDLE;
    // The overlays' commands were made with the first eye's cameras.
    const scene::Matrix worldCorrection = scene::multiply(raster.camera(world), scene::inverse(world0));
    const scene::Matrix skyCorrection = scene::multiply(raster.camera(sky), scene::inverse(sky0));
    const auto &eye = m_xrSecondEye[m_frameIndex];
    struct Restore {
      RemixNativeRuntime &runtime;
      RasterRenderer &raster;
      ~Restore() {
        raster.setClipCorrection(nullptr, nullptr);
        runtime.m_forward->selectView(0);
        raster.selectStereoEye(0);
      }
    } restore{*this, raster};
    gpu::GpuScope scope(buffer, "OpenXR second eye (Forward+)", m_swapchainExtent);
    m_forward->selectView(1);
    m_forward->prepare(buffer, raster);
    VkClearValue clear[2] = {};
    std::copy(std::begin(m_clearColor), std::end(m_clearColor), clear[0].color.float32);
    clear[1].depthStencil.depth = 1;
    const VkRenderPassBeginInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                     .renderPass = m_renderPass,
                                     .framebuffer = eye.framebuffer,
                                     .renderArea = {{0, 0}, m_swapchainExtent},
                                     .clearValueCount = 2,
                                     .pClearValues = clear};
    vkCmdBeginRenderPass(buffer, &pass, VK_SUBPASS_CONTENTS_INLINE);
    raster.setClipCorrection(&worldCorrection, &skyCorrection);
    // As the frame's: the background, the raster sky, Forward+'s world, then
    // the world's and view model's raster layers (no HUD: it is the UI layer's).
    m_forward->background(buffer);
    raster.record(buffer, true);
    m_forward->composite(buffer);
    raster.record(buffer, false, true, nullptr, {}, 0, 2);
    vkCmdEndRenderPass(buffer);
    return eye.color;
  }
} // namespace remix
