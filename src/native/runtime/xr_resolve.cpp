#include "runtime/xr_resolve.h"
#include "upscale/shaders/embedded.h"

#include <algorithm>

namespace remix::xr {
  namespace {
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    // The fragment shader's push constants (xr_eye.frag).
    struct Push {
      float centerClipFromWorld[16];
      float eyeWorldFromClip[16];
      float eyePosition[4];
      float extents[4];
      float depth[4];
      uint32_t trace[4];  // the eye's traced pixels' address, the calibration's (low, high)
      uint32_t config[4]; // texels per row, the calibration slot written, reserved
    };
    static_assert(sizeof(Push) == 208);

    void barrier(VkCommandBuffer command, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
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

  void Resolve::create(VkPhysicalDevice physical, VkDevice device, const std::array<EyeTarget, 2> &targets,
                       uint32_t slots, VkFormat centerFormat, VkExtent2D centerExtent) {
    destroy();
    m_device = device;
    m_centerFormat = centerFormat;
    m_centerExtent = centerExtent;
    try {
      // The eyes' pass: written whole; OpenXR hands its images over and takes
      // them back in COLOR_ATTACHMENT_OPTIMAL.
      const VkAttachmentDescription attachment{.format = targets[0].format,
                                               .samples = VK_SAMPLE_COUNT_1_BIT,
                                               .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                               .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                               .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                               .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      const VkSubpassDescription subpass{
          .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color};
      const VkSubpassDependency dependencies[] = {
          {.srcSubpass = VK_SUBPASS_EXTERNAL,
           .dstSubpass = 0,
           .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
           .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
           .srcAccessMask =
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
           .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT},
          {.srcSubpass = 0,
           .dstSubpass = VK_SUBPASS_EXTERNAL,
           .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
           .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
           .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
           .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT}};
      const VkRenderPassCreateInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                        .attachmentCount = 1,
                                        .pAttachments = &attachment,
                                        .subpassCount = 1,
                                        .pSubpasses = &subpass,
                                        .dependencyCount = 2,
                                        .pDependencies = dependencies};
      check(vkCreateRenderPass(device, &pass, nullptr, &m_pass));
      for (int e = 0; e < 2; ++e) {
        auto &eye = m_eyes[e];
        eye.extent = targets[e].extent;
        eye.images = targets[e].images;
        for (const auto image : eye.images) {
          const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                           .image = image,
                                           .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                           .format = targets[e].format,
                                           .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
          eye.views.push_back(VK_NULL_HANDLE);
          check(vkCreateImageView(device, &view, nullptr, &eye.views.back()));
          const VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                    .renderPass = m_pass,
                                                    .attachmentCount = 1,
                                                    .pAttachments = &eye.views.back(),
                                                    .width = eye.extent.width,
                                                    .height = eye.extent.height,
                                                    .layers = 1};
          eye.framebuffers.push_back(VK_NULL_HANDLE);
          check(vkCreateFramebuffer(device, &framebuffer, nullptr, &eye.framebuffers.back()));
        }
      }
      const VkSamplerCreateInfo sampler{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                        .magFilter = VK_FILTER_LINEAR,
                                        .minFilter = VK_FILTER_LINEAR,
                                        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(vkCreateSampler(device, &sampler, nullptr, &m_linear));
      const VkDescriptorSetLayoutBinding bindings[] = {{.binding = 0,
                                                        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                        .descriptorCount = 1,
                                                        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
                                                       {.binding = 1,
                                                        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                                        .descriptorCount = 1,
                                                        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT}};
      const VkDescriptorSetLayoutCreateInfo setLayout{
          .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
      check(vkCreateDescriptorSetLayout(device, &setLayout, nullptr, &m_setLayout));
      // Two per frame slot: the center view's copy, and (each eye rendered on
      // its own, recordViews) the second eye's.
      m_slotCount = slots;
      const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * slots};
      const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                            .maxSets = 2 * slots,
                                            .poolSizeCount = 1,
                                            .pPoolSizes = &size};
      check(vkCreateDescriptorPool(device, &pool, nullptr, &m_pool));
      const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
      const VkPipelineLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                              .setLayoutCount = 1,
                                              .pSetLayouts = &m_setLayout,
                                              .pushConstantRangeCount = 1,
                                              .pPushConstantRanges = &push};
      check(vkCreatePipelineLayout(device, &layout, nullptr, &m_layout));

      VkPhysicalDeviceMemoryProperties memory{};
      vkGetPhysicalDeviceMemoryProperties(physical, &memory);
      m_slots.resize(2 * slots);
      for (auto &slot : m_slots) {
        const VkImageCreateInfo image{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                      .imageType = VK_IMAGE_TYPE_2D,
                                      .format = centerFormat,
                                      .extent = {centerExtent.width, centerExtent.height, 1},
                                      .mipLevels = 1,
                                      .arrayLayers = 1,
                                      .samples = VK_SAMPLE_COUNT_1_BIT,
                                      .tiling = VK_IMAGE_TILING_OPTIMAL,
                                      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        check(vkCreateImage(device, &image, nullptr, &slot.image));
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, slot.image, &requirements);
        uint32_t type = 0;
        for (; type < memory.memoryTypeCount; ++type)
          if ((requirements.memoryTypeBits & (1u << type)) &&
              (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            break;
        if (type == memory.memoryTypeCount)
          throw VK_ERROR_FEATURE_NOT_PRESENT;
        const VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                              .allocationSize = requirements.size,
                                              .memoryTypeIndex = type};
        check(vkAllocateMemory(device, &allocation, nullptr, &slot.memory));
        check(vkBindImageMemory(device, slot.image, slot.memory, 0));
        const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                         .image = slot.image,
                                         .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                         .format = centerFormat,
                                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        check(vkCreateImageView(device, &view, nullptr, &slot.view));
        const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                   .descriptorPool = m_pool,
                                                   .descriptorSetCount = 1,
                                                   .pSetLayouts = &m_setLayout};
        check(vkAllocateDescriptorSets(device, &allocate, &slot.set));
      }

      VkShaderModule modules[2]{};
      try {
        const uint32_t *codes[] = {upscale::vertShader, upscale::xrEyeShader};
        const size_t sizes[] = {sizeof(upscale::vertShader), sizeof(upscale::xrEyeShader)};
        for (unsigned i = 0; i < 2; ++i) {
          const VkShaderModuleCreateInfo module{
              .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizes[i], .pCode = codes[i]};
          check(vkCreateShaderModule(device, &module, nullptr, &modules[i]));
        }
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (unsigned i = 0; i < 2; ++i)
          stages[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                       .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                       .module = modules[i],
                       .pName = "main"};
        const VkPipelineVertexInputStateCreateInfo vertex{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        const VkPipelineInputAssemblyStateCreateInfo assembly{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        const VkPipelineViewportStateCreateInfo viewportState{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        const VkPipelineRasterizationStateCreateInfo raster{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .lineWidth = 1};
        const VkPipelineMultisampleStateCreateInfo samples{.sType =
                                                               VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        const VkPipelineColorBlendAttachmentState blendAttachment{.colorWriteMask = 15};
        const VkPipelineColorBlendStateCreateInfo blend{.sType =
                                                            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                        .attachmentCount = 1,
                                                        .pAttachments = &blendAttachment};
        const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                       .dynamicStateCount = 2,
                                                       .pDynamicStates = dynamicStates};
        const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                                .stageCount = 2,
                                                .pStages = stages,
                                                .pVertexInputState = &vertex,
                                                .pInputAssemblyState = &assembly,
                                                .pViewportState = &viewportState,
                                                .pRasterizationState = &raster,
                                                .pMultisampleState = &samples,
                                                .pColorBlendState = &blend,
                                                .pDynamicState = &dynamic,
                                                .layout = m_layout,
                                                .renderPass = m_pass};
        check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline));
      } catch (...) {
        for (auto module : modules)
          if (module)
            vkDestroyShaderModule(device, module, nullptr);
        throw;
      }
      for (auto module : modules)
        vkDestroyShaderModule(device, module, nullptr);
    } catch (...) {
      destroy();
      throw;
    }
  }

  void Resolve::destroy() {
    if (!m_device)
      return;
    if (m_pipeline)
      vkDestroyPipeline(m_device, m_pipeline, nullptr);
    for (auto &slot : m_slots) {
      if (slot.view)
        vkDestroyImageView(m_device, slot.view, nullptr);
      if (slot.image)
        vkDestroyImage(m_device, slot.image, nullptr);
      if (slot.memory)
        vkFreeMemory(m_device, slot.memory, nullptr);
    }
    for (auto &eye : m_eyes) {
      for (auto framebuffer : eye.framebuffers)
        if (framebuffer)
          vkDestroyFramebuffer(m_device, framebuffer, nullptr);
      for (auto view : eye.views)
        if (view)
          vkDestroyImageView(m_device, view, nullptr);
      eye = {};
    }
    if (m_pool)
      vkDestroyDescriptorPool(m_device, m_pool, nullptr);
    if (m_layout)
      vkDestroyPipelineLayout(m_device, m_layout, nullptr);
    if (m_setLayout)
      vkDestroyDescriptorSetLayout(m_device, m_setLayout, nullptr);
    if (m_linear)
      vkDestroySampler(m_device, m_linear, nullptr);
    if (m_pass)
      vkDestroyRenderPass(m_device, m_pass, nullptr);
    m_slots.clear();
    m_pipeline = VK_NULL_HANDLE;
    m_pool = VK_NULL_HANDLE;
    m_layout = VK_NULL_HANDLE;
    m_setLayout = VK_NULL_HANDLE;
    m_linear = VK_NULL_HANDLE;
    m_pass = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_centerFormat = VK_FORMAT_UNDEFINED;
    m_centerExtent = {};
  }

  void Resolve::recordViews(VkCommandBuffer command, uint32_t slot, const std::array<VkImage, 2> &sources,
                            VkImageLayout layout, const VkDescriptorImageInfo &depth,
                            const std::array<uint32_t, 2> &images) {
    constexpr auto colorStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    for (int e = 0; e < 2; ++e) {
      auto &s = m_slots[slot + e * m_slotCount];
      const VkImage source = sources[e];
      barrier(command, source, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              colorStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
      barrier(command, s.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .extent = {m_centerExtent.width, m_centerExtent.height, 1}};
      vkCmdCopyImage(command, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      barrier(command, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
      barrier(command, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_ACCESS_TRANSFER_READ_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, colorStages);
      // The depth binding is unread in this mode; any valid image fills it.
      const VkDescriptorImageInfo infos[] = {{m_linear, s.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                             depth.imageView ? depth
                                                             : VkDescriptorImageInfo{m_linear, s.view,
                                                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
      VkWriteDescriptorSet writes[2]{};
      for (uint32_t i = 0; i < 2; ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstSet = s.set,
                     .dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                     .pImageInfo = &infos[i]};
      vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);
      const auto &eye = m_eyes[e];
      Push push{};
      push.extents[0] = float(eye.extent.width);
      push.extents[1] = float(eye.extent.height);
      push.extents[2] = float(m_centerExtent.width);
      push.extents[3] = float(m_centerExtent.height);
      push.depth[3] = 3; // the eye's own image
      const VkRenderPassBeginInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                       .renderPass = m_pass,
                                       .framebuffer = eye.framebuffers[images[e]],
                                       .renderArea = {{0, 0}, eye.extent}};
      vkCmdBeginRenderPass(command, &pass, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &s.set, 0, nullptr);
      const VkViewport viewport{0, 0, float(eye.extent.width), float(eye.extent.height), 0, 1};
      const VkRect2D scissor{{0, 0}, eye.extent};
      vkCmdSetViewport(command, 0, 1, &viewport);
      vkCmdSetScissor(command, 0, 1, &scissor);
      vkCmdPushConstants(command, m_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
      vkCmdDraw(command, 3, 1, 0, 0);
      vkCmdEndRenderPass(command);
    }
  }

  void Resolve::record(VkCommandBuffer command, uint32_t slot, VkImage target, VkImageLayout layout,
                       const VkDescriptorImageInfo &depth, const std::array<uint32_t, 2> &images,
                       const ResolveParams &params) {
    auto &s = m_slots[slot];
    constexpr auto colorStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    // The frame as it is (world and view model, no HUD) to this slot's copy.
    barrier(command, target, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            colorStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(command, s.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .extent = {m_centerExtent.width, m_centerExtent.height, 1}};
    vkCmdCopyImage(command, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &copy);
    barrier(command, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    // The slot's previous frame has completed (its fence): its set is free.
    const VkDescriptorImageInfo infos[] = {{m_linear, s.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, depth};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i)
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = s.set,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                   .pImageInfo = &infos[i]};
    vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);

    for (int e = 0; e < 2; ++e) {
      const auto &eye = m_eyes[e];
      Push push{};
      std::copy(params.centerCamera.begin(), params.centerCamera.end(), push.centerClipFromWorld);
      const auto inverse = scene::inverse(params.eyes[e]);
      std::copy(inverse.begin(), inverse.end(), push.eyeWorldFromClip);
      push.eyePosition[0] = params.eyePositions[e][0];
      push.eyePosition[1] = params.eyePositions[e][1];
      push.eyePosition[2] = params.eyePositions[e][2];
      push.eyePosition[3] = params.nearDistance;
      push.extents[0] = float(eye.extent.width);
      push.extents[1] = float(eye.extent.height);
      push.extents[2] = float(m_centerExtent.width);
      push.extents[3] = float(m_centerExtent.height);
      push.depth[0] = params.depthTerms[0];
      push.depth[1] = params.depthTerms[1];
      push.depth[2] = params.tolerance;
      push.depth[3] = float(params.mode);
      push.trace[0] = uint32_t(params.eyeTexels[e]);
      push.trace[1] = uint32_t(params.eyeTexels[e] >> 32);
      push.trace[2] = uint32_t(params.calibration);
      push.trace[3] = uint32_t(params.calibration >> 32);
      push.config[0] = params.stride;
      push.config[1] = params.slot;
      const VkRenderPassBeginInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                       .renderPass = m_pass,
                                       .framebuffer = eye.framebuffers[images[e]],
                                       .renderArea = {{0, 0}, eye.extent}};
      vkCmdBeginRenderPass(command, &pass, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &s.set, 0, nullptr);
      const VkViewport viewport{0, 0, float(eye.extent.width), float(eye.extent.height), 0, 1};
      const VkRect2D scissor{{0, 0}, eye.extent};
      vkCmdSetViewport(command, 0, 1, &viewport);
      vkCmdSetScissor(command, 0, 1, &scissor);
      vkCmdPushConstants(command, m_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
      vkCmdDraw(command, 3, 1, 0, 0);
      vkCmdEndRenderPass(command);
    }

    if (params.mirror) {
      // Diagnostic: the eyes side by side in the target (the desktop window).
      barrier(command, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT);
      for (int e = 0; e < 2; ++e) {
        const auto image = m_eyes[e].images[images[e]];
        const auto extent = m_eyes[e].extent;
        barrier(command, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const int32_t half = int32_t(m_centerExtent.width / 2);
        // Fitted into its half, aspect kept, centred vertically.
        const float scale =
            std::min(float(half) / float(extent.width), float(m_centerExtent.height) / float(extent.height));
        const int32_t w = int32_t(extent.width * scale), h = int32_t(extent.height * scale);
        const int32_t x = e * half + (half - w) / 2, y = (int32_t(m_centerExtent.height) - h) / 2;
        const VkImageBlit blit{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                               .srcOffsets = {{0, 0, 0}, {int32_t(extent.width), int32_t(extent.height), 1}},
                               .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                               .dstOffsets = {{x, y, 0}, {x + w, y + h, 1}}};
        vkCmdBlitImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        barrier(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
      }
      barrier(command, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, colorStages);
    } else {
      barrier(command, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_ACCESS_TRANSFER_READ_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, colorStages);
    }
  }
} // namespace remix::xr
