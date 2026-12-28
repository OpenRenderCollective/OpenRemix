#include "raster/gpu.h"
#include "raster/shaders/embedded.h"
#include "runtime/pipelines.h"

// Additive sprites blended in linear light (REMIXAPI_SPRITE_LINEAR_ADD_EXT).
// The target holds display values and fixed-function blending adds those, so
// light added to a dark surface is lost: many faint layers, each near nothing
// in display values, never add up to the glow a host that blends in linear
// light (D3D's SRGBWRITEENABLE) shows. The flagged sprites of a layer are
// summed instead in a linear float target, depth-tested against the frame's
// depth attachment, and one fullscreen draw adds the sum to a copy of the
// frame and encodes the result. All of it is confined to the pixels the
// sprites can reach. Nothing here exists until a frame submits such a sprite;
// the objects go with the target. Until they are ready, and wherever the
// target cannot be copied, the sprites are blended as any others.
namespace remix {
  using namespace scene;
  using namespace raster::detail;
  using namespace raster;

  namespace {
    constexpr VkFormat lightFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
  }

  bool RasterRenderer::Gpu::linearAdditive(const Draw &draw) const {
    const auto &b = draw.blend;
    // The source factors that do not read the target.
    const auto fromSource = [](uint32_t factor) {
      return factor == VK_BLEND_FACTOR_ONE || factor == VK_BLEND_FACTOR_SRC_ALPHA ||
             factor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    };
    return (draw.spriteFlags & REMIXAPI_SPRITE_LINEAR_ADD_EXT) && encodeOutput && b.enabled &&
           uint32_t(b.op) == VK_BLEND_OP_ADD && uint32_t(b.dst) == VK_BLEND_FACTOR_ONE && fromSource(uint32_t(b.src)) &&
           (b.mask & 7u) == 7u && !draw.ui && !draw.maskGroup && !draw.cutGroup &&
           draw.camera != REMIXAPI_CAMERA_TYPE_SKY;
  }

  void RasterRenderer::Gpu::destroyLinearAdd() {
    auto &l = linearAdd;
    for (auto *set : {&l.lightSet, &l.frameSet}) {
      if (*set)
        vkFreeDescriptorSets(device, pool, 1, set);
      *set = VK_NULL_HANDLE;
    }
    l.frame.reset();
    if (l.framebuffer)
      vkDestroyFramebuffer(device, l.framebuffer, nullptr);
    if (l.view)
      vkDestroyImageView(device, l.view, nullptr);
    if (l.image)
      vkDestroyImage(device, l.image, nullptr);
    if (l.memory)
      vkFreeMemory(device, l.memory, nullptr);
    if (l.sampler)
      pipeline::destroySampler(device, l.sampler, nullptr);
    if (l.composite)
      pipeline::destroyPipeline(device, l.composite, nullptr);
    for (auto shader : {l.vertex, l.fragment})
      if (shader)
        pipeline::destroyShaderModule(device, shader, nullptr);
    if (l.layout)
      pipeline::destroyPipelineLayout(device, l.layout, nullptr);
    if (l.pass)
      pipeline::destroyRenderPass(device, l.pass, nullptr);
    l = {};
  }

  bool RasterRenderer::Gpu::prepareLinearAdd() {
    auto &l = linearAdd;
    if (l.failed || !pass || targetFormat == VK_FORMAT_UNDEFINED)
      return false;
    if (l.composite && l.framebuffer)
      return true;
    if (!l.pass) {
      const auto attachmentStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      const auto attachmentAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      // The light was last sampled (the other layer's or frame's composite),
      // the depth last written by the target pass, which resumes on it.
      const VkSubpassDependency dependencies[] = {
          {.srcSubpass = VK_SUBPASS_EXTERNAL,
           .dstSubpass = 0,
           .srcStageMask = attachmentStages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
           .dstStageMask = attachmentStages,
           .srcAccessMask = attachmentAccess | VK_ACCESS_SHADER_READ_BIT,
           .dstAccessMask = attachmentAccess},
          {.srcSubpass = 0,
           .dstSubpass = VK_SUBPASS_EXTERNAL,
           .srcStageMask = attachmentStages,
           .dstStageMask = attachmentStages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
           .srcAccessMask = attachmentAccess,
           .dstAccessMask = attachmentAccess | VK_ACCESS_SHADER_READ_BIT}};
      const VkAttachmentDescription attachments[] = {{.format = lightFormat,
                                                      .samples = VK_SAMPLE_COUNT_1_BIT,
                                                      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                                      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                                      .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                     {.format = depthFormat,
                                                      .samples = VK_SAMPLE_COUNT_1_BIT,
                                                      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                                      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                      .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                                      .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
      const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      const VkAttachmentReference depthReference = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                            .colorAttachmentCount = 1,
                                            .pColorAttachments = &color,
                                            .pDepthStencilAttachment = &depthReference};
      const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                           .attachmentCount = 2,
                                           .pAttachments = attachments,
                                           .subpassCount = 1,
                                           .pSubpasses = &subpass,
                                           .dependencyCount = 2,
                                           .pDependencies = dependencies};
      check(pipeline::createRenderPass(device, &info, nullptr, &l.pass));
    }
    if (!l.sampler) {
      const VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                        .magFilter = VK_FILTER_NEAREST,
                                        .minFilter = VK_FILTER_NEAREST,
                                        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(pipeline::createSampler(device, &info, nullptr, &l.sampler));
    }
    if (!l.layout) {
      const VkDescriptorSetLayout sets[] = {setLayout, setLayout};
      const VkPipelineLayoutCreateInfo info = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sets};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &l.layout));
    }
    const auto module = [&](VkShaderModule &out, const uint32_t *code, size_t bytes) {
      if (out)
        return;
      const VkShaderModuleCreateInfo info = {
          .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code};
      check(pipeline::createShaderModule(device, &info, nullptr, &out));
    };
    module(l.vertex, haloVertShader, sizeof(haloVertShader));
    module(l.fragment, linearAddShader, sizeof(linearAddShader));
    if (!l.composite) {
      const VkPipelineShaderStageCreateInfo stages[] = {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                         .stage = VK_SHADER_STAGE_VERTEX_BIT,
                                                         .module = l.vertex,
                                                         .pName = "main"},
                                                        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                                                         .module = l.fragment,
                                                         .pName = "main"}};
      const VkPipelineVertexInputStateCreateInfo input = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      const VkPipelineInputAssemblyStateCreateInfo assembly = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
          .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      const VkPipelineViewportStateCreateInfo viewport = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
      const VkPipelineRasterizationStateCreateInfo raster = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
          .polygonMode = VK_POLYGON_MODE_FILL,
          .cullMode = VK_CULL_MODE_NONE,
          .frontFace = VK_FRONT_FACE_CLOCKWISE,
          .lineWidth = 1};
      const VkPipelineMultisampleStateCreateInfo samples = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
          .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkPipelineDepthStencilStateCreateInfo noDepth = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      // The shader has blended already; the target keeps its alpha.
      const VkPipelineColorBlendAttachmentState blend = {
          .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
      const VkPipelineColorBlendStateCreateInfo blending = {
          .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
          .attachmentCount = 1,
          .pAttachments = &blend};
      const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      const VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                        .dynamicStateCount = 2,
                                                        .pDynamicStates = dynamicStates};
      const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                                 .stageCount = 2,
                                                 .pStages = stages,
                                                 .pVertexInputState = &input,
                                                 .pInputAssemblyState = &assembly,
                                                 .pViewportState = &viewport,
                                                 .pRasterizationState = &raster,
                                                 .pMultisampleState = &samples,
                                                 .pDepthStencilState = &noDepth,
                                                 .pColorBlendState = &blending,
                                                 .pDynamicState = &dynamic,
                                                 .layout = l.layout,
                                                 .renderPass = pass};
      VkPipeline result = VK_NULL_HANDLE;
      const auto status = pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
      if (status != VK_SUCCESS) {
        if (result)
          pipeline::destroyPipeline(device, result, nullptr);
        if (status == VK_NOT_READY)
          return false; // still compiling: asked for again by the next frame
        check(status);
      }
      l.composite = result;
    }
    // The light, at target resolution, and the frame's copy.
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    .imageType = VK_IMAGE_TYPE_2D,
                                    .format = lightFormat,
                                    .extent = {extent.width, extent.height, 1},
                                    .mipLevels = 1,
                                    .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    check(vkCreateImage(device, &info, nullptr, &l.image));
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device, l.image, &requirements);
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    check(vkAllocateMemory(device, &allocation, nullptr, &l.memory));
    check(vkBindImageMemory(device, l.image, l.memory, 0));
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                        .image = l.image,
                                        .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                        .format = lightFormat,
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    check(vkCreateImageView(device, &view, nullptr, &l.view));
    l.frame = image(extent.width, extent.height, 1, targetFormat, false);
    const auto sampled = [&](VkDescriptorSet &set, VkImageView source) {
      const VkDescriptorSetAllocateInfo sets = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                .descriptorPool = pool,
                                                .descriptorSetCount = 1,
                                                .pSetLayouts = &setLayout};
      check(vkAllocateDescriptorSets(device, &sets, &set));
      const VkDescriptorImageInfo described = {l.sampler, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                          .dstSet = set,
                                          .dstBinding = 0,
                                          .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                          .pImageInfo = &described};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    };
    sampled(l.lightSet, l.view);
    sampled(l.frameSet, l.frame->view);
    const VkImageView views[] = {l.view, depth->view};
    const VkFramebufferCreateInfo framebuffer = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                 .renderPass = l.pass,
                                                 .attachmentCount = 2,
                                                 .pAttachments = views,
                                                 .width = extent.width,
                                                 .height = extent.height,
                                                 .layers = 1};
    check(vkCreateFramebuffer(device, &framebuffer, nullptr, &l.framebuffer));
    return true;
  }

  bool RasterRenderer::linearAdds(int layer) const {
    return m_gpu && layer >= 1 && layer <= 2 && m_gpu->linearAdd.groups[layer - 1].area.extent.width;
  }

  void RasterRenderer::recordLinearLight(VkCommandBuffer command, int layer, VkImage target, VkImageLayout layout) {
    auto &g = *m_gpu;
    auto &l = g.linearAdd;
    const auto &area = l.groups[layer - 1].area;
    const VkClearValue clear[2] = {};
    const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                         .renderPass = l.pass,
                                         .framebuffer = l.framebuffer,
                                         .renderArea = area,
                                         .clearValueCount = 2,
                                         .pClearValues = clear};
    vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    recordCommands(command, false, false, nullptr, {}, layer, layer, 0, Sprites::Linear);
    vkCmdEndRenderPass(command);

    // The frame below the sprites, for the composite to add to.
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier barriers[2] = {{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                         .oldLayout = layout,
                                         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .image = target,
                                         .subresourceRange = range},
                                        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                         .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .image = l.frame->image,
                                         .subresourceRange = range}};
    vkCmdPipelineBarrier(command,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    const VkImageCopy copy = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .srcOffset = {area.offset.x, area.offset.y, 0},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstOffset = {area.offset.x, area.offset.y, 0},
                              .extent = {area.extent.width, area.extent.height, 1}};
    vkCmdCopyImage(command, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l.frame->image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = layout;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 2, barriers);
  }

  void RasterRenderer::recordLinearComposite(VkCommandBuffer command, int layer) {
    auto &g = *m_gpu;
    auto &l = g.linearAdd;
    const VkViewport viewport = {0, 0, float(g.extent.width), float(g.extent.height), 0, 1};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &l.groups[layer - 1].area);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, l.composite);
    const VkDescriptorSet sets[] = {l.lightSet, l.frameSet};
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, l.layout, 0, 2, sets, 0, nullptr);
    vkCmdDraw(command, 3, 1, 0, 0);
  }
} // namespace remix
