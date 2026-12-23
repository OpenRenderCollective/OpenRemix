#include "postfx/lens_flare_over.h"
#include "postfx/shaders/embedded.h"
#include "runtime/pipelines.h"
#include <cstdio>

namespace remix::postfx {
  namespace {
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    // Mirrored by shaders/lens_flare_over.frag.
    struct Push {
      uint32_t display;
      float peakNits, paperWhiteNits;
    };
    VkImageMemoryBarrier barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags source,
                                 VkAccessFlags destination) {
      return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
              .srcAccessMask = source,
              .dstAccessMask = destination,
              .oldLayout = from,
              .newLayout = to,
              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
              .image = image,
              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    }
  } // namespace
  struct LensFlareOver::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkDescriptorSetLayout postLayout{}, setLayout{};
    VkPipelineLayout layout{};
    VkSampler sampler{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    // Of the target below.
    VkPipeline pipeline{};
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkDeviceSize bytes{};
    VkRenderPass pass{};
    VkFormat format{};
    VkExtent2D size{};
    bool failed = false; // until the target changes
    void releaseTarget() {
      if (pipeline)
        pipeline::destroyPipeline(device, pipeline, nullptr);
      if (view)
        vkDestroyImageView(device, view, nullptr);
      if (image)
        vkDestroyImage(device, image, nullptr);
      if (memory)
        vkFreeMemory(device, memory, nullptr);
      pipeline = {}, view = {}, image = {}, memory = {}, bytes = 0;
    }
    ~Gpu() {
      releaseTarget();
      if (pool)
        vkDestroyDescriptorPool(device, pool, nullptr);
      if (layout)
        pipeline::destroyPipelineLayout(device, layout, nullptr);
      if (setLayout)
        pipeline::destroyDescriptorSetLayout(device, setLayout, nullptr);
      if (sampler)
        pipeline::destroySampler(device, sampler, nullptr);
    }
    void createLayout() {
      const VkSamplerCreateInfo samplerInfo{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(pipeline::createSampler(device, &samplerInfo, nullptr, &sampler));
      const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                 VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
      const VkDescriptorSetLayoutCreateInfo setInfo{
          .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
      check(pipeline::createDescriptorSetLayout(device, &setInfo, nullptr, &setLayout));
      const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
      const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                                .maxSets = 1,
                                                .poolSizeCount = 1,
                                                .pPoolSizes = &poolSize};
      check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
      const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                 .descriptorPool = pool,
                                                 .descriptorSetCount = 1,
                                                 .pSetLayouts = &setLayout};
      check(vkAllocateDescriptorSets(device, &allocate, &set));
      const VkDescriptorSetLayout sets[] = {setLayout, postLayout};
      const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
      const VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                            .setLayoutCount = 2,
                                            .pSetLayouts = sets,
                                            .pushConstantRangeCount = 1,
                                            .pPushConstantRanges = &push};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &layout));
    }
    void createImage() {
      const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .imageType = VK_IMAGE_TYPE_2D,
                                   .format = format,
                                   .extent = {size.width, size.height, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
      check(vkCreateImage(device, &info, nullptr, &image));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, image, &requirements);
      VkPhysicalDeviceMemoryProperties types;
      vkGetPhysicalDeviceMemoryProperties(physical, &types);
      uint32_t type = 0;
      while (type < types.memoryTypeCount &&
             (!(requirements.memoryTypeBits & (1u << type)) ||
              !(types.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
        ++type;
      if (type == types.memoryTypeCount)
        throw VK_ERROR_FEATURE_NOT_PRESENT;
      const VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                            .allocationSize = requirements.size,
                                            .memoryTypeIndex = type};
      check(vkAllocateMemory(device, &allocation, nullptr, &memory));
      check(vkBindImageMemory(device, image, memory, 0));
      bytes = requirements.size;
      const VkImageViewCreateInfo viewInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                           .image = image,
                                           .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                           .format = format,
                                           .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(device, &viewInfo, nullptr, &view));
      const VkDescriptorImageInfo sampled{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = 0,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &sampled};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    // VK_NOT_READY: it is compiling, ask again.
    VkResult createPipeline() {
      const uint32_t *code[] = {flareOverVertShader, flareOverFragShader};
      const size_t sizes[] = {sizeof(flareOverVertShader), sizeof(flareOverFragShader)};
      VkShaderModule modules[2]{};
      VkPipelineShaderStageCreateInfo stages[2]{};
      VkResult result = VK_SUCCESS;
      for (uint32_t i = 0; i < 2 && result == VK_SUCCESS; ++i) {
        pipeline::nameCode(code[i], "lens flare over raster");
        const VkShaderModuleCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizes[i], .pCode = code[i]};
        result = pipeline::createShaderModule(device, &info, nullptr, &modules[i]);
        stages[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                     .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                     .module = modules[i],
                     .pName = "main"};
      }
      const VkPipelineVertexInputStateCreateInfo input{.sType =
                                                           VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      const VkPipelineInputAssemblyStateCreateInfo assembly{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
          .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      const VkPipelineViewportStateCreateInfo viewport{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
      const VkPipelineRasterizationStateCreateInfo raster{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
          .polygonMode = VK_POLYGON_MODE_FILL,
          .cullMode = VK_CULL_MODE_NONE,
          .lineWidth = 1};
      const VkPipelineMultisampleStateCreateInfo multisample{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
          .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkPipelineDepthStencilStateCreateInfo depth{.sType =
                                                            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      // Alpha is kept.
      const VkPipelineColorBlendAttachmentState attachment{
          .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
      const VkPipelineColorBlendStateCreateInfo blending{.sType =
                                                             VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                         .attachmentCount = 1,
                                                         .pAttachments = &attachment};
      const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                     .dynamicStateCount = 2,
                                                     .pDynamicStates = states};
      const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                              .stageCount = 2,
                                              .pStages = stages,
                                              .pVertexInputState = &input,
                                              .pInputAssemblyState = &assembly,
                                              .pViewportState = &viewport,
                                              .pRasterizationState = &raster,
                                              .pMultisampleState = &multisample,
                                              .pDepthStencilState = &depth,
                                              .pColorBlendState = &blending,
                                              .pDynamicState = &dynamic,
                                              .layout = layout,
                                              .renderPass = pass};
      if (result == VK_SUCCESS)
        result = pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
      for (auto module : modules)
        if (module)
          pipeline::destroyShaderModule(device, module, nullptr);
      return result;
    }
  };
  LensFlareOver::LensFlareOver(VkPhysicalDevice physical, VkDevice device, VkDescriptorSetLayout post)
      : m_gpu(std::make_unique<Gpu>()) {
    m_gpu->physical = physical;
    m_gpu->device = device;
    m_gpu->postLayout = post;
  }
  LensFlareOver::~LensFlareOver() = default;
  bool LensFlareOver::prepare(VkRenderPass pass, VkFormat format, VkExtent2D size) {
    auto &g = *m_gpu;
    if (g.pass != pass || g.format != format || g.size.width != size.width || g.size.height != size.height) {
      g.releaseTarget();
      g.pass = pass;
      g.format = format;
      g.size = size;
      g.failed = false;
    }
    if (g.failed)
      return false;
    try {
      if (!g.layout)
        g.createLayout();
      if (!g.pipeline) {
        const auto result = g.createPipeline();
        if (result == VK_NOT_READY)
          return false;
        check(result);
      }
      if (!g.view)
        g.createImage();
      return true;
    } catch (VkResult result) {
      if (result == VK_ERROR_DEVICE_LOST)
        throw;
      g.failed = true;
      std::fprintf(stderr, "Lens flares cannot be drawn over raster (Vulkan %d); it covers them.\n", int(result));
      return false;
    }
  }
  void LensFlareOver::capture(VkCommandBuffer command, VkImage target, VkImageLayout layout) {
    auto &g = *m_gpu;
    constexpr VkAccessFlags drawn = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    // The last frame's reads of the copy end before this one's write.
    VkImageMemoryBarrier barriers[] = {barrier(target, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
                                       barrier(g.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                               0, VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(command,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .extent = {g.size.width, g.size.height, 1}};
    vkCmdCopyImage(command, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &copy);
    barriers[0] = barrier(target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_ACCESS_TRANSFER_READ_BIT, drawn);
    barriers[1] = barrier(g.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 2, barriers);
  }
  void LensFlareOver::draw(VkCommandBuffer command, VkDescriptorSet post, const scene::DisplayOutput &display) const {
    const auto &g = *m_gpu;
    const VkViewport viewport{0, 0, float(g.size.width), float(g.size.height), 0, 1};
    const VkRect2D scissor{{0, 0}, g.size};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipeline);
    const VkDescriptorSet sets[] = {g.set, post};
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 2, sets, 0, nullptr);
    const Push push{display.mode(), display.peakNits, display.paperWhiteNits};
    vkCmdPushConstants(command, g.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdDraw(command, 3, 1, 0, 0);
  }
  uint64_t LensFlareOver::memoryBytes() const { return m_gpu->bytes; }
} // namespace remix::postfx
