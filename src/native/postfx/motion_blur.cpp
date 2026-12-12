#include "postfx/motion_blur.h"
#include "platform/gpu_frames.h"
#include "platform/gpu_timers.h"
#include "postfx/shaders/embedded.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <utility>
#include <vector>

namespace remix::postfx {
  namespace {
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    void barrier(VkCommandBuffer command) {
      VkMemoryBarrier memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                             .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                             .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                           &memory, 0, nullptr, 0, nullptr);
    }
    struct Image {
      VkDevice device{};
      VkImage handle{};
      VkImageView view{};
      VkDeviceMemory memory{};
      VkExtent2D size{};
      VkDeviceSize bytes{};
      ~Image() {
        if (view)
          vkDestroyImageView(device, view, nullptr);
        if (handle)
          vkDestroyImage(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    std::unique_ptr<Image> image(VkPhysicalDevice physical, VkDevice device, VkExtent2D size, VkFormat format) {
      auto out = std::make_unique<Image>();
      out->device = device;
      out->size = size;
      VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                             .imageType = VK_IMAGE_TYPE_2D,
                             .format = format,
                             .extent = {size.width, size.height, 1},
                             .mipLevels = 1,
                             .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
      check(vkCreateImage(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, out->handle, &requirements);
      out->bytes = requirements.size;
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(physical, &memory);
      uint32_t type = UINT32_MAX;
      for (uint32_t i = 0; i < memory.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((requirements.memoryTypeBits & (1u << i)) &&
            (memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
          type = i;
      if (type == UINT32_MAX)
        throw VK_ERROR_FEATURE_NOT_PRESENT;
      VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                      .allocationSize = requirements.size,
                                      .memoryTypeIndex = type};
      check(vkAllocateMemory(device, &allocation, nullptr, &out->memory));
      check(vkBindImageMemory(device, out->handle, out->memory, 0));
      VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                 .image = out->handle,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = format,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(device, &view, nullptr, &out->view));
      return out;
    }
    // Mirrored by shaders/motion_blur.comp.
    struct Push {
      int32_t display[2], guides[2], tileCount[2];
      int32_t tile;
      uint32_t frame;
      float shutter, maxLength;
      int32_t maxSamples;
      uint32_t flags;
    };
    static_assert(sizeof(Push) == 48);
    enum Pass : uint32_t { Info, Tile, Neighbour, Gather, PassCount };
    // The images of one frame size, and the sets that name them.
    struct Targets {
      VkDevice device{};
      VkExtent2D display{}, guides{}, tiles{};
      VkFormat format{};
      int32_t tile = 0;
      std::unique_ptr<Image> info, tileMax, neighbourMax, blurred;
      VkDescriptorPool pool{};
      VkDescriptorSet sets[gpuFrameCount][PassCount]{};
      bool initialized = false;
      uint32_t retiredFrames = 0;
      ~Targets() {
        if (pool)
          vkDestroyDescriptorPool(device, pool, nullptr);
      }
    };
  } // namespace

  struct MotionBlur::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkPipeline pipelines[PassCount + 1]{}; // the last: the gather for a 32-bit float frame
    VkSampler linear{}, nearest{};
    std::unique_ptr<Targets> targets;
    // Replaced targets, until the frames that recorded them have finished.
    std::vector<std::unique_ptr<Targets>> retired;
    bool failed = false;
    ~Gpu() {
      for (auto pipeline : pipelines)
        if (pipeline)
          pipeline::destroyPipeline(device, pipeline, nullptr);
      if (layout)
        pipeline::destroyPipelineLayout(device, layout, nullptr);
      if (setLayout)
        pipeline::destroyDescriptorSetLayout(device, setLayout, nullptr);
      if (linear)
        pipeline::destroySampler(device, linear, nullptr);
      if (nearest)
        pipeline::destroySampler(device, nearest, nullptr);
    }
    void createLayout() {
      if (layout)
        return;
      VkSamplerCreateInfo sampler{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR,
                                  .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(pipeline::createSampler(device, &sampler, nullptr, &linear));
      sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
      check(pipeline::createSampler(device, &sampler, nullptr, &nearest));
      VkDescriptorSetLayoutBinding bindings[8]{};
      for (uint32_t i = 0; i < 8; ++i)
        bindings[i] = {i, i < 7 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo set{
          .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 8, .pBindings = bindings};
      check(pipeline::createDescriptorSetLayout(device, &set, nullptr, &setLayout));
      VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
      VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 1,
                                      .pSetLayouts = &setLayout,
                                      .pushConstantRangeCount = 1,
                                      .pPushConstantRanges = &push};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &layout));
    }
    // A pipeline that is still compiling is requested again by the next
    // frame. False while one is not ready.
    bool createPipelines(bool wide) {
      const uint32_t *code[] = {blurInfoShader, blurTileShader, blurNeighbourShader, blurGatherShader,
                                blurGatherWideShader};
      const size_t bytes[] = {sizeof(blurInfoShader), sizeof(blurTileShader), sizeof(blurNeighbourShader),
                              sizeof(blurGatherShader), sizeof(blurGatherWideShader)};
      const char *names[] = {"motion blur info", "motion blur tile", "motion blur neighbour", "motion blur gather",
                             "motion blur gather (32-bit float)"};
      bool ready = true;
      for (uint32_t i = 0; i < PassCount + 1; ++i) {
        if (pipelines[i] || i == (wide ? uint32_t(Gather) : uint32_t(PassCount)))
          continue;
        pipeline::nameCode(code[i], names[i]);
        VkShaderModule module{};
        VkShaderModuleCreateInfo moduleInfo{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes[i], .pCode = code[i]};
        check(pipeline::createShaderModule(device, &moduleInfo, nullptr, &module));
        VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                   .module = module,
                                                   .pName = "main"},
                                         .layout = layout};
        VkPipeline created{};
        const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
        pipeline::destroyShaderModule(device, module, nullptr);
        if (result == VK_SUCCESS) {
          pipelines[i] = created;
          continue;
        }
        if (created)
          pipeline::destroyPipeline(device, created, nullptr);
        if (result != VK_NOT_READY)
          check(result);
        ready = false;
      }
      return ready;
    }
    void createTargets(const MotionBlurInputs &inputs) {
      auto next = std::make_unique<Targets>();
      next->device = device;
      next->display = inputs.display;
      next->guides = inputs.guides;
      next->format = inputs.format;
      // 40 pixels at 1080p; a blur reaches two tiles to each side.
      next->tile = std::max<int32_t>(int32_t(inputs.display.height) / 27, 8);
      next->tiles = {(inputs.display.width + uint32_t(next->tile) - 1) / uint32_t(next->tile),
                     (inputs.display.height + uint32_t(next->tile) - 1) / uint32_t(next->tile)};
      next->info = image(physical, device, inputs.guides, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->tileMax = image(physical, device, next->tiles, VK_FORMAT_R16G16_SFLOAT);
      next->neighbourMax = image(physical, device, next->tiles, VK_FORMAT_R16G16_SFLOAT);
      next->blurred = image(physical, device, inputs.display, inputs.format);
      const uint32_t sets = gpuFrameCount * PassCount;
      VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 7},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, sets}};
      VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .maxSets = sets,
                                      .poolSizeCount = 2,
                                      .pPoolSizes = sizes};
      check(vkCreateDescriptorPool(device, &pool, nullptr, &next->pool));
      for (auto &slot : next->sets)
        for (auto &set : slot) {
          VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                 .descriptorPool = next->pool,
                                                 .descriptorSetCount = 1,
                                                 .pSetLayouts = &setLayout};
          check(vkAllocateDescriptorSets(device, &allocation, &set));
        }
      if (targets)
        retired.push_back(std::move(targets));
      targets = std::move(next);
    }
  };

  MotionBlur::MotionBlur(VkPhysicalDevice physical, VkDevice device) : m_gpu(std::make_unique<Gpu>()) {
    m_gpu->physical = physical;
    m_gpu->device = device;
  }
  MotionBlur::~MotionBlur() = default;

  uint64_t MotionBlur::memoryBytes() const {
    const auto &t = m_gpu->targets;
    return t ? t->info->bytes + t->tileMax->bytes + t->neighbourMax->bytes + t->blurred->bytes : 0;
  }

  bool MotionBlur::record(VkCommandBuffer command, uint32_t slot, const MotionBlurInputs &inputs,
                          const MotionBlurOptions &options) {
    auto &g = *m_gpu;
    // Targets a resize replaced: the frames that recorded them are done once
    // every submission slot has been recorded again.
    for (auto &old : g.retired)
      ++old->retiredFrames;
    std::erase_if(g.retired, [](const auto &old) { return old->retiredFrames > gpuFrameCount + 1; });
    const bool wide = inputs.format == VK_FORMAT_R32G32B32A32_SFLOAT;
    if (g.failed || slot >= gpuFrameCount || !inputs.color.view || !inputs.motion.view || !inputs.depth.view ||
        !inputs.mask.view || !inputs.display.width || !inputs.display.height || !inputs.guides.width ||
        !inputs.guides.height || (!wide && inputs.format != VK_FORMAT_R16G16B16A16_SFLOAT) || !(options.shutter > 0))
      return false;
    try {
      g.createLayout();
      if (!g.createPipelines(wide))
        return false;
      const auto *t = g.targets.get();
      if (!t || t->display.width != inputs.display.width || t->display.height != inputs.display.height ||
          t->guides.width != inputs.guides.width || t->guides.height != inputs.guides.height ||
          t->format != inputs.format)
        g.createTargets(inputs);
    } catch (VkResult) {
      g.failed = true;
      return false;
    }
    auto &t = *g.targets;
    if (!t.initialized) {
      for (auto *im : {t.info.get(), t.tileMax.get(), t.neighbourMax.get(), t.blurred.get()}) {
        VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                                                VK_ACCESS_TRANSFER_READ_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                               .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = im->handle,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
      }
      t.initialized = true;
    }
    const Push push{.display = {int32_t(t.display.width), int32_t(t.display.height)},
                    .guides = {int32_t(t.guides.width), int32_t(t.guides.height)},
                    .tileCount = {int32_t(t.tiles.width), int32_t(t.tiles.height)},
                    .tile = t.tile,
                    .frame = inputs.frame,
                    .shutter = std::min(options.shutter, 4.f),
                    .maxLength = float(t.tile * 2),
                    .maxSamples = int32_t(std::clamp(options.samples, 3u, 64u)),
                    .flags = options.maskedOnly ? 1u : 0u};
    const VkImageView outputs[PassCount] = {t.info->view, t.tileMax->view, t.neighbourMax->view, t.blurred->view};
    const VkExtent2D sizes[PassCount] = {t.guides, t.tiles, t.tiles, t.display};
    const char *names[PassCount] = {"Motion blur vectors", "Motion blur tiles", "Motion blur neighbourhoods",
                                    "Motion blur"};
    barrier(command);
    for (uint32_t pass = 0; pass < PassCount; ++pass) {
      const auto set = t.sets[slot][pass];
      // Every pass names every input; it reads the ones written before it.
      const VkDescriptorImageInfo images[8] = {{g.linear, inputs.color.view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, inputs.motion.view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, inputs.depth.view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, inputs.mask.view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, t.info->view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, t.tileMax->view, VK_IMAGE_LAYOUT_GENERAL},
                                               {g.nearest, t.neighbourMax->view, VK_IMAGE_LAYOUT_GENERAL},
                                               {VK_NULL_HANDLE, outputs[pass], VK_IMAGE_LAYOUT_GENERAL}};
      VkWriteDescriptorSet writes[8]{};
      for (uint32_t i = 0; i < 8; ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstSet = set,
                     .dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType =
                         i < 7 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     .pImageInfo = &images[i]};
      vkUpdateDescriptorSets(g.device, 8, writes, 0, nullptr);
      gpu::GpuScope scope(command, names[pass], sizes[pass]);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g.pipelines[pass == Gather && wide ? uint32_t(PassCount) : pass]);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 0, 1, &set, 0, nullptr);
      vkCmdPushConstants(command, g.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(command, (sizes[pass].width + 7) / 8, (sizes[pass].height + 7) / 8, 1);
      scope.close();
      barrier(command);
    }
    // Back into the frame: what reads it afterwards reads it blurred.
    const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .extent = {t.display.width, t.display.height, 1}};
    vkCmdCopyImage(command, t.blurred->handle, VK_IMAGE_LAYOUT_GENERAL, inputs.color.image, VK_IMAGE_LAYOUT_GENERAL, 1,
                   &copy);
    barrier(command);
    return true;
  }
} // namespace remix::postfx
