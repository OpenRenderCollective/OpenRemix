#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "runtime/raw_light.h"
#include "runtime/runtime.h"
#include "upscale/shaders/embedded.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <utility>

namespace remix::raw {
  namespace {
    void check(VkResult result, const std::string &step) {
      if (result != VK_SUCCESS)
        throw std::runtime_error(step + " failed (Vulkan " + std::to_string(int(result)) + ")");
    }
    // raw_light.frag's Settings.
    struct Push {
      float size[2];
      float colorScale;
      float miss;
      float source[2];
      float target[2];
      uint32_t flags;
    };
    enum : uint32_t { depthInAlpha = 1, viewDistance = 2, noDepth = 4 };
  } // namespace

  Output::Output(VkDevice device, uint32_t queueFamily, uint32_t slots)
      : m_device(device), m_family(queueFamily), m_slots(slots) {}

  Output::~Output() { destroy(); }

  void Output::open(const remixapi_RawLightOutputEXT &output) {
    m_extent = {output.width, output.height};
    m_colorScale = output.colorScale > 0 ? output.colorScale : 1;
    m_count = output.depthTexture ? 2 : 1;
    if (output.depthTexture)
      if (const char *problem = depthTarget(output.depth, m_depth))
        throw std::runtime_error(problem);
    openImage(m_images[0], VK_FORMAT_R16G16B16A16_SFLOAT, output.colorTexture, "the colour texture");
    if (output.depthTexture)
      openImage(m_images[1], VK_FORMAT_R32_SFLOAT, output.depthTexture, "the depth texture");
    openFence(output.fence);
    createPass();
  }

  void Output::openImage(Image &out, VkFormat format, void *handle, const char *name) {
#if defined(_WIN32)
    const std::string opening = std::string("opening ") + name;
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {m_extent.width, m_extent.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    // As the host's bind flags: render target and shader resource.
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    check(vkCreateImage(m_device, &image, nullptr, &out.image), opening + ": the image");
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(m_device, out.image, &need);
    uint32_t bits = need.memoryTypeBits;
    const auto properties = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
        vkGetDeviceProcAddr(m_device, "vkGetMemoryWin32HandlePropertiesKHR"));
    VkMemoryWin32HandlePropertiesKHR allowed{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    // A driver may not answer for a handle it can open: then the image's types.
    if (properties &&
        properties(m_device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, handle, &allowed) == VK_SUCCESS &&
        (bits & allowed.memoryTypeBits))
      bits &= allowed.memoryTypeBits;
    uint32_t type = 0;
    while (type < 32 && !(bits & (1u << type)))
      ++type;
    if (type == 32)
      throw std::runtime_error(opening + ": no memory type");
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = out.image;
    VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    import.handle = handle;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    allocate.allocationSize = need.size;
    allocate.memoryTypeIndex = type;
    check(vkAllocateMemory(m_device, &allocate, nullptr, &out.memory),
          opening + " (is it a shared NT handle of the right format and size, from the same card?)");
    check(vkBindImageMemory(m_device, out.image, out.memory, 0), opening + ": binding its memory");
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(vkCreateImageView(m_device, &view, nullptr, &out.view), opening + ": the view");
#else
    (void)out, (void)format, (void)handle, (void)name;
    throw std::runtime_error("Direct3D 11 textures need Windows");
#endif
  }

  void Output::openFence(void *handle) {
#if defined(_WIN32)
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    const VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    check(vkCreateSemaphore(m_device, &create, nullptr, &m_fence), "making the fence's semaphore");
    const auto importFence = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
        vkGetDeviceProcAddr(m_device, "vkImportSemaphoreWin32HandleKHR"));
    if (!importFence)
      throw std::runtime_error("the driver cannot open a shared fence");
    VkImportSemaphoreWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    import.semaphore = m_fence;
    import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    import.handle = handle;
    check(importFence(m_device, &import), "opening the shared fence");
#else
    (void)handle;
#endif
  }

  void Output::createPass() {
    // One nearest sampler: the shader fetches texels.
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(m_device, &sampler, nullptr, &m_sampler), "the raw light sampler");
    VkDescriptorSetLayoutBinding bindings[2]{};
    for (uint32_t i = 0; i < 2; ++i)
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo setLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setLayout.bindingCount = 2;
    setLayout.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(m_device, &setLayout, nullptr, &m_setLayout), "the raw light set layout");
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * m_slots};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = m_slots;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    check(vkCreateDescriptorPool(m_device, &pool, nullptr, &m_pool), "the raw light descriptor pool");
    const std::vector<VkDescriptorSetLayout> layouts(m_slots, m_setLayout);
    m_sets.resize(m_slots);
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sets.descriptorPool = m_pool;
    sets.descriptorSetCount = m_slots;
    sets.pSetLayouts = layouts.data();
    check(vkAllocateDescriptorSets(m_device, &sets, m_sets.data()), "the raw light descriptor sets");
    const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &m_setLayout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(m_device, &layout, nullptr, &m_layout), "the raw light pipeline layout");

    // Written whole; GENERAL throughout (record's barriers).
    VkAttachmentDescription attachments[2]{};
    const VkFormat formats[] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT};
    VkAttachmentReference references[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      attachments[i].format = formats[i];
      attachments[i].samples = VK_SAMPLE_COUNT_1_BIT;
      attachments[i].loadOp = attachments[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      attachments[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      attachments[i].initialLayout = attachments[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
      references[i] = {i, VK_IMAGE_LAYOUT_GENERAL};
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = m_count;
    subpass.pColorAttachments = references;
    VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pass.attachmentCount = m_count;
    pass.pAttachments = attachments;
    pass.subpassCount = 1;
    pass.pSubpasses = &subpass;
    check(vkCreateRenderPass(m_device, &pass, nullptr, &m_pass), "the raw light render pass");
    const VkImageView views[] = {m_images[0].view, m_images[1].view};
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = m_pass;
    framebuffer.attachmentCount = m_count;
    framebuffer.pAttachments = views;
    framebuffer.width = m_extent.width;
    framebuffer.height = m_extent.height;
    framebuffer.layers = 1;
    check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &m_framebuffer), "the raw light framebuffer");

    VkShaderModule modules[2]{};
    const uint32_t *codes[] = {upscale::vertShader, upscale::rawLightShader};
    const size_t sizes[] = {sizeof(upscale::vertShader), sizeof(upscale::rawLightShader)};
    VkResult result = VK_SUCCESS;
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (uint32_t i = 0; i < 2 && result == VK_SUCCESS; ++i) {
      VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      module.codeSize = sizes[i];
      module.pCode = codes[i];
      result = vkCreateShaderModule(m_device, &module, nullptr, &modules[i]);
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
      stages[i].module = modules[i];
      stages[i].pName = "main";
    }
    if (result == VK_SUCCESS) {
      const VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      const VkViewport viewport{0, 0, float(m_extent.width), float(m_extent.height), 0, 1};
      const VkRect2D scissor{{0, 0}, m_extent};
      VkPipelineViewportStateCreateInfo viewports{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      viewports.viewportCount = viewports.scissorCount = 1;
      viewports.pViewports = &viewport;
      viewports.pScissors = &scissor;
      VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      raster.polygonMode = VK_POLYGON_MODE_FILL;
      raster.lineWidth = 1;
      VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
      VkPipelineColorBlendAttachmentState written[2]{};
      written[0].colorWriteMask = written[1].colorWriteMask = 15;
      VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      blend.attachmentCount = m_count;
      blend.pAttachments = written;
      VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      info.stageCount = 2;
      info.pStages = stages;
      info.pVertexInputState = &vertex;
      info.pInputAssemblyState = &assembly;
      info.pViewportState = &viewports;
      info.pRasterizationState = &raster;
      info.pMultisampleState = &samples;
      info.pColorBlendState = &blend;
      info.layout = m_layout;
      info.renderPass = m_pass;
      result = vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipeline);
    }
    for (auto module : modules)
      if (module)
        vkDestroyShaderModule(m_device, module, nullptr);
    check(result, "the raw light pipeline");
  }

  void Output::record(VkCommandBuffer command, uint32_t slot, const Source &source, const DepthTarget &depth) {
    const VkDescriptorSet set = m_sets[slot];
    const VkDescriptorImageInfo infos[] = {
        {m_sampler, source.color, VK_IMAGE_LAYOUT_GENERAL},
        {m_sampler, source.depth ? source.depth : source.color, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[i].dstSet = set;
      writes[i].dstBinding = i;
      writes[i].descriptorCount = 1;
      writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);

    // The frame's images, written by the upscaler, the tracer or motion blur.
    VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    written.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1,
                         &written, 0, nullptr, 0, nullptr);
    // From the host. Its old content goes (UNDEFINED), so no layout has to be
    // agreed on. The source stage is the one the host's value is waited for at.
    VkImageMemoryBarrier barriers[2]{};
    for (uint32_t i = 0; i < m_count; ++i) {
      auto &b = barriers[i];
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
      b.dstQueueFamilyIndex = m_family;
      b.image = m_images[i].image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(command, waitStage, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                         m_count, barriers);

    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = m_pass;
    begin.framebuffer = m_framebuffer;
    begin.renderArea = {{0, 0}, m_extent};
    vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &set, 0, nullptr);
    const Push push{{float(m_extent.width), float(m_extent.height)},
                    m_colorScale,
                    depth.miss,
                    {source.terms.a, source.terms.b},
                    {depth.terms.a, depth.terms.b},
                    (source.depth ? 0u : depthInAlpha) | (depth.viewDistance ? viewDistance : 0u) |
                        (source.haveTerms && m_count > 1 ? 0u : noDepth)};
    vkCmdPushConstants(command, m_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdDraw(command, 3, 1, 0, 0);
    vkCmdEndRenderPass(command);

    // Back to the host, in GENERAL.
    for (uint32_t i = 0; i < m_count; ++i) {
      auto &b = barriers[i];
      b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      b.dstAccessMask = 0;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      std::swap(b.srcQueueFamilyIndex, b.dstQueueFamilyIndex);
    }
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, m_count, barriers);
  }

  void Output::destroy() {
    if (m_pipeline)
      vkDestroyPipeline(m_device, m_pipeline, nullptr);
    if (m_framebuffer)
      vkDestroyFramebuffer(m_device, m_framebuffer, nullptr);
    if (m_pass)
      vkDestroyRenderPass(m_device, m_pass, nullptr);
    if (m_layout)
      vkDestroyPipelineLayout(m_device, m_layout, nullptr);
    if (m_pool)
      vkDestroyDescriptorPool(m_device, m_pool, nullptr);
    if (m_setLayout)
      vkDestroyDescriptorSetLayout(m_device, m_setLayout, nullptr);
    if (m_sampler)
      vkDestroySampler(m_device, m_sampler, nullptr);
    if (m_fence)
      vkDestroySemaphore(m_device, m_fence, nullptr);
    for (auto &image : m_images) {
      if (image.view)
        vkDestroyImageView(m_device, image.view, nullptr);
      if (image.image)
        vkDestroyImage(m_device, image.image, nullptr);
      if (image.memory)
        vkFreeMemory(m_device, image.memory, nullptr);
    }
  }
} // namespace remix::raw

namespace remix {
  namespace {
    std::string luidText(const uint8_t *luid) {
      char text[17];
      for (int i = 0; i < 8; ++i)
        std::snprintf(text + 2 * i, 3, "%02x", luid[i]);
      return text;
    }
    // Looked up: a Vulkan 1.2 function, which older loaders do not export.
    VkResult signalFence(VkDevice device, VkSemaphore fence, uint64_t value) {
      const auto call = reinterpret_cast<PFN_vkSignalSemaphore>(vkGetDeviceProcAddr(device, "vkSignalSemaphore"));
      VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
      signal.semaphore = fence;
      signal.value = value;
      return call ? call(device, &signal) : VK_ERROR_INITIALIZATION_FAILED;
    }
    bool given(const uint8_t *luid) {
      return std::any_of(luid, luid + 8, [](uint8_t b) { return b != 0; });
    }
  } // namespace

  bool RemixNativeRuntime::deviceLuid(VkPhysicalDevice device, uint8_t *luid) const {
    if (m_instanceApiVersion < VK_API_VERSION_1_1)
      return false;
    VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
    vkGetPhysicalDeviceProperties2(device, &properties);
    if (!identity.deviceLUIDValid)
      return false;
    std::copy_n(identity.deviceLUID, 8, luid);
    return true;
  }

  // What the device needs for raw light, added to its extensions. An empty
  // answer: supported (the caller enables timeline semaphores), else why not.
  std::string RemixNativeRuntime::enableRawLight(VkPhysicalDevice device, std::vector<const char *> &extensions) const {
#if defined(_WIN32)
    if (!m_traceSupported)
      return "the device cannot run the path tracer";
    if (m_instanceApiVersion < VK_API_VERSION_1_2)
      return "it needs Vulkan 1.2";
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceFeatures2 available{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &timeline};
    vkGetPhysicalDeviceFeatures2(device, &available);
    if (!timeline.timelineSemaphore)
      return "the driver has no timeline semaphores";
    const char *needed[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    for (const char *extension : needed)
      if (!supportsDeviceExtension(device, extension))
        return std::string("the driver lacks ") + extension;
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkPhysicalDeviceExternalSemaphoreInfo fence{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &type};
    fence.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    VkExternalSemaphoreProperties support{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(device, &fence, &support);
    if (!(support.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
      return "the driver cannot open a Direct3D fence";
    for (const char *extension : needed)
      if (std::none_of(extensions.begin(), extensions.end(),
                       [&](const char *p) { return std::strcmp(p, extension) == 0; }))
        extensions.push_back(extension);
    return {};
#else
    (void)device, (void)extensions;
    return "raw light needs Windows (Direct3D 11 textures)";
#endif
  }

  void RemixNativeRuntime::rawLightMessage(const std::string &message) {
    std::lock_guard lock(m_rawStatus.mutex);
    if (m_rawStatus.message == message)
      return;
    m_rawStatus.message = message;
    if (!message.empty())
      SDL_Log("OpenRemix raw light: %s", message.c_str());
  }

  remixapi_ErrorCode RemixNativeRuntime::configureRawLight(const remixapi_RawLightOutputEXT *output) {
    if (!m_initialized)
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    if (!output && !m_rawLight)
      return REMIXAPI_ERROR_CODE_SUCCESS;
    waitRenderThread();
    if (m_failed)
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    releasePendingRawFrame();
    if (!drainRawLight(false)) {
      rawLightMessage("the output cannot change: the graphics card still waits for the host's fence value " +
                      std::to_string(m_rawLastWait) + " (signalled and flushed?)");
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
    m_rawLight.reset();
    {
      std::lock_guard lock(m_rawStatus.mutex);
      m_rawStatus.submitted = m_rawStatus.written = 0;
      m_rawStatus.message.clear();
    }
    if (!output) {
      if (m_rawTargetImage) {
        vkDeviceWaitIdle(m_device);
        destroySwapchain();
        destroyRawTarget();
      }
      SDL_Log("OpenRemix raw light: off");
      return REMIXAPI_ERROR_CODE_SUCCESS;
    }
    if (!m_rawLightUnavailable.empty()) {
      rawLightMessage("unavailable: " + m_rawLightUnavailable);
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    }
    uint8_t luid[8];
    if (given(output->adapterLuid) && deviceLuid(m_physicalDevice, luid) &&
        !std::equal(luid, luid + 8, output->adapterLuid)) {
      rawLightMessage(std::string("the host's Direct3D device is on another graphics card (LUID ") +
                      luidText(output->adapterLuid) + ") than OpenRemix (" + m_properties.deviceName + ", " +
                      luidText(luid) + "): pass remixapi_RawLightStartupEXT at startup");
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    try {
      auto next = std::make_unique<raw::Output>(m_device, m_queueFamily, gpuFrameCount);
      next->open(*output);
      if (m_headless && !m_sharedImage)
        createRawTarget({output->width, output->height});
      m_rawLight = std::move(next);
      m_rawLastWait = 0;
    } catch (const std::exception &error) {
      rawLightMessage(error.what());
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    } catch (VkResult result) {
      rawLightMessage("the windowless target failed (Vulkan " + std::to_string(int(result)) + ")");
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
    SDL_Log("OpenRemix raw light: %ux%u, %s depth, %s, colour x %g", output->width, output->height,
            output->depthTexture ? "with" : "without", m_headless ? "no window" : "beside the window",
            double(m_rawLight->colorScale()));
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::setRawLightFrame(const remixapi_RawLightFrameEXT &frame) {
    if (!m_initialized)
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    if (!m_rawLight)
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    // (A fence that goes back, or a wait for its own signal, hangs the queue.)
    if (frame.signalValue <= frame.waitValue || frame.signalValue <= m_rawLight->acceptedSignal)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    raw::Frame next{frame.waitValue, frame.signalValue, m_rawLight->depth()};
    if (frame.depth && raw::depthTarget(*frame.depth, next.depth))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    m_rawLight->acceptedSignal = frame.signalValue;
    m_rawPending = next; // one set twice: the later value satisfies waits for the earlier
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode RemixNativeRuntime::rawLightStatus(remixapi_RawLightStatusEXT &status) {
    if (!m_initialized)
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    const uint32_t size = status.structSize;
    status = {};
    status.structSize = size;
    status.supported = m_rawLightUnavailable.empty();
    status.active = m_rawLight != nullptr;
    status.windowless = m_headless;
    status.sceneLightPerValue = 1;
    if (m_rawLight) {
      status.width = m_rawLight->extent().width;
      status.height = m_rawLight->extent().height;
      status.sceneLightPerValue = 1 / m_rawLight->colorScale();
    }
    std::lock_guard lock(m_rawStatus.mutex);
    status.submittedValue = m_rawStatus.submitted;
    status.writtenValue = m_rawStatus.written;
    status.exposure = m_rawStatus.exposure;
    const std::string &message =
        m_rawStatus.message.empty() && !m_rawLight ? m_rawLightUnavailable : m_rawStatus.message;
    std::snprintf(status.message, sizeof(status.message), "%s", message.c_str());
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  void RemixNativeRuntime::recordRawLight(VkCommandBuffer command, const RasterRenderer &raster) {
    const auto linear = m_pathTracer->linearFrame();
    if (!linear.color)
      return;
    gpu::GpuScope scope(command, "Raw light output", m_rawLight->extent());
    raw::Source source{linear.color, linear.depth, {}, false};
    // The world camera, whose depth the frame's is (also with a view model:
    // NativeResources::applyViewModel).
    source.haveTerms = raw::depthTerms(raster.camera(REMIXAPI_CAMERA_TYPE_WORLD).data(), source.terms);
    m_rawLight->record(command, m_frameIndex, source, m_rawFrame->depth);
    m_rawRecorded = true;
    const float exposure =
        m_traceOptions.exposure * (m_traceOptions.autoExposure ? postProcessingStatistics().exposure : 1.f);
    std::lock_guard lock(m_rawStatus.mutex);
    m_rawStatus.exposure = exposure;
  }

  // The frame's submission, with the raw light output's fence when it has one.
  VkResult RemixNativeRuntime::submitFrame(const VkSubmitInfo &submit, VkFence fence) {
    if (!m_rawFrame || !m_rawLight)
      return vkQueueSubmit(m_queue, 1, &submit, fence);
    constexpr size_t limit = 2 + FrameGeneration::maxGenerated;
    std::array<VkSemaphore, limit> waits{}, signals{};
    std::array<VkPipelineStageFlags, limit> stages{};
    std::array<uint64_t, limit> waitValues{}, signalValues{}; // the binary semaphores' are ignored
    const uint32_t waitCount = submit.waitSemaphoreCount, signalCount = submit.signalSemaphoreCount;
    std::copy_n(submit.pWaitSemaphores, waitCount, waits.begin());
    std::copy_n(submit.pWaitDstStageMask, waitCount, stages.begin());
    std::copy_n(submit.pSignalSemaphores, signalCount, signals.begin());
    waits[waitCount] = signals[signalCount] = m_rawLight->fence();
    stages[waitCount] = raw::Output::waitStage;
    waitValues[waitCount] = m_rawFrame->wait;
    signalValues[signalCount] = m_rawFrame->signal;
    VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, submit.pNext};
    values.waitSemaphoreValueCount = waitCount + 1;
    values.pWaitSemaphoreValues = waitValues.data();
    values.signalSemaphoreValueCount = signalCount + 1;
    values.pSignalSemaphoreValues = signalValues.data();
    VkSubmitInfo with = submit;
    with.pNext = &values;
    with.waitSemaphoreCount = waitCount + 1;
    with.pWaitSemaphores = waits.data();
    with.pWaitDstStageMask = stages.data();
    with.signalSemaphoreCount = signalCount + 1;
    with.pSignalSemaphores = signals.data();
    const VkResult result = vkQueueSubmit(m_queue, 1, &with, fence);
    if (result != VK_SUCCESS)
      return result; // finishRawFrame signals it
    m_rawLastWait = m_rawFrame->wait;
    {
      std::lock_guard lock(m_rawStatus.mutex);
      m_rawStatus.submitted = m_rawFrame->signal;
      if (m_rawRecorded)
        m_rawStatus.written = m_rawFrame->signal;
    }
    rawLightMessage(m_rawRecorded ? ""
                    : m_loading   ? "no picture yet: the renderer is still preparing"
                                  : "no picture: the path tracer drew no frame (another backend, or the scene is off)");
    m_rawFrame.reset();
    return result;
  }

  // A frame that was not submitted: the host may already wait for its value.
  void RemixNativeRuntime::releaseRawFrame(const raw::Frame &frame) {
    if (!m_rawLight)
      return;
    const VkSemaphore fence = m_rawLight->fence();
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    values.waitSemaphoreValueCount = values.signalSemaphoreValueCount = 1;
    values.pWaitSemaphoreValues = &frame.wait;
    values.pSignalSemaphoreValues = &frame.signal;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values};
    submit.waitSemaphoreCount = submit.signalSemaphoreCount = 1;
    submit.pWaitSemaphores = submit.pSignalSemaphores = &fence;
    submit.pWaitDstStageMask = &stage;
    VkResult result;
    {
      std::lock_guard lock(m_queueMutex);
      result = vkQueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE);
    }
    if (result != VK_SUCCESS) {
      if (signalFence(m_device, fence, frame.signal) != VK_SUCCESS)
        SDL_Log("OpenRemix raw light: fence value %llu cannot be signalled (Vulkan %d); the host must stop waiting",
                (unsigned long long)frame.signal, int(result));
      return;
    }
    m_rawLastWait = frame.wait;
    std::lock_guard lock(m_rawStatus.mutex);
    m_rawStatus.submitted = frame.signal;
  }

  void RemixNativeRuntime::finishRawFrame() {
    if (const auto frame = std::exchange(m_rawFrame, std::nullopt))
      releaseRawFrame(*frame);
  }

  void RemixNativeRuntime::releasePendingRawFrame() {
    if (!m_rawPending)
      return;
    waitRenderThread(); // its frame's value comes first
    if (const auto frame = std::exchange(m_rawPending, std::nullopt))
      releaseRawFrame(*frame);
  }

  // Waits until the queue has finished everything that uses the host's
  // textures and fence. Bounded: a host that never signals the value a frame
  // waits for must not hold this thread. `ending`: signal that value instead,
  // so that the device can be waited for.
  bool RemixNativeRuntime::drainRawLight(bool ending) {
    if (!m_rawLight || !m_device || m_deviceLost)
      return true;
    if (!m_rawDrain) {
      const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      if (vkCreateFence(m_device, &info, nullptr, &m_rawDrain) != VK_SUCCESS)
        return false;
    }
    if (!m_rawDrainPending) {
      std::lock_guard lock(m_queueMutex);
      vkResetFences(m_device, 1, &m_rawDrain);
      // An empty submission's fence signals when the queue's earlier work is done.
      const VkResult submitted = vkQueueSubmit(m_queue, 0, nullptr, m_rawDrain);
      if (submitted != VK_SUCCESS)
        return submitted == VK_ERROR_DEVICE_LOST;
      m_rawDrainPending = true;
    }
    VkResult result = vkWaitForFences(m_device, 1, &m_rawDrain, VK_TRUE, 2000000000);
    if (result == VK_TIMEOUT && ending) {
      SDL_Log("OpenRemix raw light: the host never signalled fence value %llu; signalled for it",
              (unsigned long long)m_rawLastWait);
      if (signalFence(m_device, m_rawLight->fence(), m_rawLastWait) == VK_SUCCESS)
        result = vkWaitForFences(m_device, 1, &m_rawDrain, VK_TRUE, 2000000000);
    }
    if (result == VK_TIMEOUT)
      return false;
    m_rawDrainPending = false;
    return true;
  }

  // Without a window (headless) and without an editor's shared frame: the
  // image the frame's composite draws into, which nobody sees. The tracer, its
  // upscaler and the raster layers are sized to it.
  void RemixNativeRuntime::createRawTarget(VkExtent2D extent) {
    if (m_rawTargetImage && m_swapchainExtent.width == extent.width && m_swapchainExtent.height == extent.height)
      return;
    vkDeviceWaitIdle(m_device);
    destroySwapchain();
    destroyRawTarget();
    const auto require = [](VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    };
    try {
      VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      image.imageType = VK_IMAGE_TYPE_2D;
      image.format = VK_FORMAT_R8G8B8A8_UNORM;
      image.extent = {extent.width, extent.height, 1};
      image.mipLevels = image.arrayLayers = 1;
      image.samples = VK_SAMPLE_COUNT_1_BIT;
      image.tiling = VK_IMAGE_TILING_OPTIMAL;
      image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      require(vkCreateImage(m_device, &image, nullptr, &m_rawTargetImage));
      VkMemoryRequirements need;
      vkGetImageMemoryRequirements(m_device, m_rawTargetImage, &need);
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memory);
      uint32_t type = 0;
      while (type < memory.memoryTypeCount &&
             !((need.memoryTypeBits & (1u << type)) &&
               (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
        ++type;
      if (type == memory.memoryTypeCount)
        throw VK_ERROR_FEATURE_NOT_PRESENT;
      VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocate.allocationSize = need.size;
      allocate.memoryTypeIndex = type;
      require(vkAllocateMemory(m_device, &allocate, nullptr, &m_rawTargetMemory));
      require(vkBindImageMemory(m_device, m_rawTargetImage, m_rawTargetMemory, 0));
      m_rawTargetReady = false;
      m_swapchainImages = {m_rawTargetImage};
      m_swapchainFormat = image.format;
      m_swapchainExtent = extent;
      VkFormatProperties properties{};
      vkGetPhysicalDeviceFormatProperties(m_physicalDevice, image.format, &properties);
      const auto blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
      m_snapshotSupported = (properties.optimalTilingFeatures & blit) == blit;
      if (createAttachments() != REMIXAPI_ERROR_CODE_SUCCESS || (m_gui && !initializeUiVulkan()))
        throw VK_ERROR_INITIALIZATION_FAILED;
    } catch (...) {
      destroySwapchain();
      destroyRawTarget();
      throw;
    }
  }

  void RemixNativeRuntime::prepareRawTarget(VkCommandBuffer command) {
    if (!m_rawTargetImage || m_rawTargetReady)
      return;
    // The frame's passes take a headless target in GENERAL.
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = m_rawTargetImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &barrier);
    m_rawTargetReady = true;
  }

  void RemixNativeRuntime::destroyRawTarget() {
    if (m_rawTargetImage)
      vkDestroyImage(m_device, m_rawTargetImage, nullptr);
    if (m_rawTargetMemory)
      vkFreeMemory(m_device, m_rawTargetMemory, nullptr);
    m_rawTargetImage = VK_NULL_HANDLE;
    m_rawTargetMemory = VK_NULL_HANDLE;
    m_rawTargetReady = false;
  }

  void RemixNativeRuntime::destroyRawLight() {
    m_rawPending.reset();
    m_rawFrame.reset();
    m_rawLight.reset();
    destroyRawTarget();
    if (m_rawDrain)
      vkDestroyFence(m_device, m_rawDrain, nullptr);
    m_rawDrain = VK_NULL_HANDLE;
    m_rawDrainPending = m_rawRecorded = false;
    m_rawLastWait = 0;
    std::lock_guard lock(m_rawStatus.mutex);
    m_rawStatus.submitted = m_rawStatus.written = 0;
    m_rawStatus.exposure = 1;
    m_rawStatus.message.clear();
  }
} // namespace remix
