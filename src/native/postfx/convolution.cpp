#include "postfx/convolution.h"
#include "platform/gpu_frames.h"
#include "platform/gpu_timers.h"
#include "postfx/shaders/embedded.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#define STBI_ONLY_HDR
#define STBI_WINDOWS_UTF8
#define STBI_MAX_DIMENSIONS 4096
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <image/stb_image.h>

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
    uint32_t memoryType(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags flags) {
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(physical, &memory);
      for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags)
          return i;
      throw VK_ERROR_FEATURE_NOT_PRESENT;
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
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT};
      check(vkCreateImage(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, out->handle, &requirements);
      out->bytes = requirements.size;
      VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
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
    struct Staging {
      VkDevice device{};
      VkBuffer handle{};
      VkDeviceMemory memory{};
      ~Staging() {
        if (handle)
          vkDestroyBuffer(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    std::unique_ptr<Staging> staging(VkPhysicalDevice physical, VkDevice device, const void *data, size_t bytes) {
      auto out = std::make_unique<Staging>();
      out->device = device;
      VkBufferCreateInfo info{
          .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
      check(vkCreateBuffer(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, out->handle, &requirements);
      VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      check(vkAllocateMemory(device, &allocation, nullptr, &out->memory));
      check(vkBindBufferMemory(device, out->handle, out->memory, 0));
      void *mapped{};
      check(vkMapMemory(device, out->memory, 0, bytes, 0, &mapped));
      std::memcpy(mapped, data, bytes);
      vkUnmapMemory(device, out->memory);
      return out;
    }
    void toGeneral(VkCommandBuffer command, VkImage image) {
      VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                             .dstAccessMask =
                                 VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                             .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                             .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .image = image,
                             .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
    }
    // Mirrored by shaders/convolution.comp.
    struct Push {
      uint32_t n{}, logN{}, flags{}, steps{};
      float region[2]{}, display[2]{};
      float threshold{}, knee{}, limit{}, contrast{};
      float blades{}, roundness{}, rotation{}, vanes{};
      float vaneWidth{}, dust{}, seed{}, dispersion{};
      float patternPerKernel{}, aperture{}, unused[2]{};
    };
    static_assert(sizeof(Push) == 96);
    // Mirrored by shaders/convolution.comp's Sky.
    struct SkyUniform {
      float inverseCamera[16];
      float sun[4];
      uint32_t guides[4];
    };
    static_assert(sizeof(SkyUniform) == 96);
    enum Flag : uint32_t {
      Vertical = 1,
      Inverse = 2,
      OnB = 4,
      Resolve = 8,
      ApertureImage = 16,
      KernelImage = 32,
      Masked = 64
    };
    enum Pass : uint32_t { Aperture, Fft, Pattern, Disperse, Split, Prefilter, Multiply, Mask, PassCount };
    // 0-4 storage images, 5-7 samplers, 8 the mask (storage), 9 the sky's
    // depth (sampler), 10 the sky's uniform.
    constexpr uint32_t bindingCount = 11;
    VkDescriptorType bindingType(uint32_t binding) {
      return binding < 5 || binding == 8 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
             : binding == 10             ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                         : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
    // The grid's images, and the sets that name them.
    struct Targets {
      VkDevice device{};
      uint32_t n = 0;
      std::unique_ptr<Image> a, b, k1, k2, result;
      VkDescriptorPool pool{};
      VkDescriptorSet sets[gpuFrameCount]{};
      bool initialized = false;
      ~Targets() {
        if (pool)
          vkDestroyDescriptorPool(device, pool, nullptr);
      }
      uint64_t bytes() const { return a->bytes + b->bytes + k1->bytes + k2->bytes + result->bytes; }
    };
    // What the kernel is made from: a change makes it again.
    struct KernelKey {
      uint32_t n = 0, blades = 0, vanes = 0, seed = 0, steps = 0;
      float size = 0, contrast = 0, roundness = 0, rotation = 0, vaneWidth = 0, dust = 0, dispersion = 0;
      std::string path;
      bool aperture = true;
      bool operator==(const KernelKey &) const = default;
    };
    // What the frame's spread depends on besides the frame.
    struct FrameKey {
      VkImageView frame{};
      uint32_t width = 0, height = 0;
      float threshold = 0, knee = 0, limit = 0;
      bool masked = false;
      float sun[4]{};
      bool operator==(const FrameKey &) const = default;
    };
    // Resources a replacement left, until the frames that recorded them are done.
    struct Retired {
      std::unique_ptr<Targets> targets;
      std::unique_ptr<Image> image;
      std::unique_ptr<Staging> staging;
      uint32_t frames = 0;
    };
  } // namespace

  struct Convolution::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkPipeline pipelines[PassCount]{};
    VkSampler edge{}, border{};
    std::unique_ptr<Targets> targets;
    std::unique_ptr<Image> dummy, source;
    // The sky mask at the frame's size, and a 1 x 1 stand-in while it is off.
    std::unique_ptr<Image> mask, dummyMask;
    bool masked = false;
    std::unique_ptr<Staging> upload; // the source's pixels, until recorded
    // The sky mask's uniform, one per submission slot (host-visible).
    VkBuffer skyBuffers[gpuFrameCount]{};
    VkDeviceMemory skyMemory{};
    SkyUniform *skyMapped{};
    std::vector<Retired> retired;
    std::string loadedPath, failure;
    bool loadedAperture = true, failed = false, dummyReady = false;
    bool kernelValid = false, frameValid = false;
    KernelKey kernel;
    FrameKey frame;
    float scale[2]{};
    ~Gpu() {
      for (auto pipeline : pipelines)
        if (pipeline)
          pipeline::destroyPipeline(device, pipeline, nullptr);
      if (layout)
        pipeline::destroyPipelineLayout(device, layout, nullptr);
      if (setLayout)
        pipeline::destroyDescriptorSetLayout(device, setLayout, nullptr);
      if (edge)
        pipeline::destroySampler(device, edge, nullptr);
      if (border)
        pipeline::destroySampler(device, border, nullptr);
      for (auto buffer : skyBuffers)
        if (buffer)
          vkDestroyBuffer(device, buffer, nullptr);
      if (skyMemory)
        vkFreeMemory(device, skyMemory, nullptr);
    }
    void retire(std::unique_ptr<Targets> t, std::unique_ptr<Image> im, std::unique_ptr<Staging> s) {
      if (t || im || s)
        retired.push_back({std::move(t), std::move(im), std::move(s)});
    }
    void createLayout() {
      if (layout)
        return;
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      // The transform's workgroup: 256 threads over a line of 1024 vec4.
      if (properties.limits.maxComputeWorkGroupInvocations < 256 ||
          properties.limits.maxComputeWorkGroupSize[0] < 256 ||
          properties.limits.maxComputeSharedMemorySize < 1024 * 16) {
        failure = "Convolution bloom needs 256-thread workgroups with 16 KiB of shared memory.";
        throw VK_ERROR_FEATURE_NOT_PRESENT;
      }
      VkSamplerCreateInfo sampler{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR,
                                  .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(pipeline::createSampler(device, &sampler, nullptr, &edge));
      sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      sampler.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      check(pipeline::createSampler(device, &sampler, nullptr, &border));
      VkDescriptorSetLayoutBinding bindings[bindingCount]{};
      for (uint32_t i = 0; i < bindingCount; ++i)
        bindings[i] = {i, bindingType(i), 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = bindingCount,
                                          .pBindings = bindings};
      check(pipeline::createDescriptorSetLayout(device, &set, nullptr, &setLayout));
      VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
      VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 1,
                                      .pSetLayouts = &setLayout,
                                      .pushConstantRangeCount = 1,
                                      .pPushConstantRanges = &push};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &layout));
      dummy = image(physical, device, {1, 1}, VK_FORMAT_R16G16B16A16_SFLOAT);
      dummyMask = image(physical, device, {1, 1}, VK_FORMAT_R32_SFLOAT);
      // The sky uniforms share one host-visible allocation.
      VkBufferCreateInfo bufferInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = sizeof(SkyUniform),
                                    .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
      for (auto &buffer : skyBuffers)
        check(vkCreateBuffer(device, &bufferInfo, nullptr, &buffer));
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, skyBuffers[0], &requirements);
      const VkDeviceSize stride =
          (requirements.size + requirements.alignment - 1) / requirements.alignment * requirements.alignment;
      VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = stride * gpuFrameCount,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      check(vkAllocateMemory(device, &allocation, nullptr, &skyMemory));
      for (uint32_t i = 0; i < gpuFrameCount; ++i)
        check(vkBindBufferMemory(device, skyBuffers[i], skyMemory, stride * i));
      void *mapped{};
      check(vkMapMemory(device, skyMemory, 0, VK_WHOLE_SIZE, 0, &mapped));
      skyMapped = static_cast<SkyUniform *>(mapped);
      skyStride = stride;
    }
    VkDeviceSize skyStride = 0;
    SkyUniform &skyUniform(uint32_t slot) {
      return *reinterpret_cast<SkyUniform *>(reinterpret_cast<char *>(skyMapped) + skyStride * slot);
    }
    // False while a pipeline is still compiling: the next frame asks again.
    bool createPipelines() {
      const uint32_t *code[] = {convApertureShader, convFftShader,       convPatternShader,  convDisperseShader,
                                convSplitShader,    convPrefilterShader, convMultiplyShader, convMaskShader};
      const size_t bytes[] = {sizeof(convApertureShader), sizeof(convFftShader),   sizeof(convPatternShader),
                              sizeof(convDisperseShader), sizeof(convSplitShader), sizeof(convPrefilterShader),
                              sizeof(convMultiplyShader), sizeof(convMaskShader)};
      const char *names[] = {"convolution bloom aperture", "convolution bloom FFT",     "convolution bloom pattern",
                             "convolution bloom disperse", "convolution bloom split",   "convolution bloom prefilter",
                             "convolution bloom multiply", "convolution bloom sky mask"};
      bool ready = true;
      for (uint32_t i = 0; i < PassCount; ++i) {
        if (pipelines[i])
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
    void createTargets(uint32_t n) {
      auto next = std::make_unique<Targets>();
      next->device = device;
      next->n = n;
      next->a = image(physical, device, {n, n}, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->b = image(physical, device, {n, n}, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->k1 = image(physical, device, {n, n}, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->k2 = image(physical, device, {n, n}, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->result = image(physical, device, {n, n}, VK_FORMAT_R16G16B16A16_SFLOAT);
      VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpuFrameCount * 6},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, gpuFrameCount * 4},
                                      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, gpuFrameCount}};
      VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .maxSets = gpuFrameCount,
                                      .poolSizeCount = 3,
                                      .pPoolSizes = sizes};
      check(vkCreateDescriptorPool(device, &pool, nullptr, &next->pool));
      for (auto &set : next->sets) {
        VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = next->pool,
                                               .descriptorSetCount = 1,
                                               .pSetLayouts = &setLayout};
        check(vkAllocateDescriptorSets(device, &allocation, &set));
      }
      retire(std::move(targets), nullptr, nullptr);
      targets = std::move(next);
      kernelValid = frameValid = false;
    }
    // Reads the aperture or kernel image (linear: an aperture's 8-bit values
    // as transmission, a kernel's as sRGB-encoded light).
    void loadSource(const std::string &path, bool aperture) {
      if (path == loadedPath && aperture == loadedAperture)
        return;
      loadedPath = path;
      loadedAperture = aperture;
      failure.clear();
      retire(nullptr, std::move(source), std::move(upload));
      kernelValid = false;
      if (path.empty())
        return;
      stbi_ldr_to_hdr_gamma(aperture ? 1.f : 2.2f);
      stbi_ldr_to_hdr_scale(1.f);
      int width = 0, height = 0, channels = 0;
      float *pixels = stbi_loadf(path.c_str(), &width, &height, &channels, 4);
      if (!pixels) {
        failure = "Convolution bloom: cannot read " + path + " (" + stbi_failure_reason() + ")";
        return;
      }
      source = image(physical, device, {uint32_t(width), uint32_t(height)}, VK_FORMAT_R32G32B32A32_SFLOAT);
      upload = staging(physical, device, pixels, size_t(width) * size_t(height) * 4 * sizeof(float));
      stbi_image_free(pixels);
    }
    void dispatch(VkCommandBuffer command, Pass pass, VkDescriptorSet set, const Push &push, uint32_t x, uint32_t y) {
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[pass]);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(command, x, y, 1);
      barrier(command);
    }
    // A 2D transform: every row, then every column (inverse: the reverse).
    void transform(VkCommandBuffer command, VkDescriptorSet set, Push push, uint32_t flags) {
      push.flags = flags & ~uint32_t(Resolve);
      if (flags & Inverse)
        push.flags |= Vertical;
      dispatch(command, Fft, set, push, push.n, 1);
      push.flags = (flags & Inverse) ? flags : (flags | Vertical);
      dispatch(command, Fft, set, push, push.n, 1);
    }
  };

  Convolution::Convolution(VkPhysicalDevice physical, VkDevice device) : m_gpu(std::make_unique<Gpu>()) {
    m_gpu->physical = physical;
    m_gpu->device = device;
  }
  Convolution::~Convolution() = default;

  VkImageView Convolution::output() const { return m_gpu->targets ? m_gpu->targets->result->view : VK_NULL_HANDLE; }
  VkImage Convolution::outputImage() const { return m_gpu->targets ? m_gpu->targets->result->handle : VK_NULL_HANDLE; }
  VkImageView Convolution::mask() const { return m_gpu->masked && m_gpu->mask ? m_gpu->mask->view : VK_NULL_HANDLE; }
  float Convolution::uvScale(int axis) const { return m_gpu->scale[axis & 1]; }
  uint64_t Convolution::memoryBytes() const {
    const auto &g = *m_gpu;
    return (g.targets ? g.targets->bytes() : 0) + (g.source ? g.source->bytes : 0) + (g.mask ? g.mask->bytes : 0);
  }
  const std::string &Convolution::failure() const { return m_gpu->failure; }

  bool Convolution::record(VkCommandBuffer command, uint32_t slot, VkImageView frame, VkImageLayout layout,
                           VkExtent2D display, const ConvolutionOptions &options, bool changed, const SkyMask &sky) {
    auto &g = *m_gpu;
    for (auto &old : g.retired)
      ++old.frames;
    std::erase_if(g.retired, [](const Retired &old) { return old.frames > gpuFrameCount + 1; });
    if (g.failed || slot >= gpuFrameCount || !frame || !display.width || !display.height)
      return false;
    const uint32_t n = options.quality ? 1024 : 512, logN = options.quality ? 10 : 9;
    try {
      g.createLayout();
      if (!g.createPipelines())
        return false;
      if (!g.targets || g.targets->n != n)
        g.createTargets(n);
      g.loadSource(options.kernelPath, options.kernelIsAperture);
      g.masked = options.skyMask && sky.depth && sky.guides.width && sky.guides.height;
      if (g.masked && (!g.mask || g.mask->size.width != display.width || g.mask->size.height != display.height)) {
        g.retire(nullptr, std::move(g.mask), nullptr);
        g.mask = image(g.physical, g.device, display, VK_FORMAT_R32_SFLOAT);
        toGeneral(command, g.mask->handle);
      }
    } catch (VkResult) {
      g.failed = true;
      return false;
    }
    auto &t = *g.targets;
    if (!t.initialized) {
      for (auto *im : {t.a.get(), t.b.get(), t.k1.get(), t.k2.get(), t.result.get()})
        toGeneral(command, im->handle);
      t.initialized = true;
    }
    if (!g.dummyReady) {
      toGeneral(command, g.dummy->handle);
      toGeneral(command, g.dummyMask->handle);
      const VkClearColorValue black{};
      const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(command, g.dummy->handle, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
      vkCmdClearColorImage(command, g.dummyMask->handle, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
      g.dummyReady = true;
    }
    if (g.upload) {
      toGeneral(command, g.source->handle);
      const VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {g.source->size.width, g.source->size.height, 1}};
      vkCmdCopyBufferToImage(command, g.upload->handle, g.source->handle, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      g.retire(nullptr, nullptr, std::move(g.upload));
    }
    barrier(command);

    // The frame fills half the grid's width (or height, if taller), at its
    // origin: a kernel reaching half the grid then spreads light across the
    // whole frame without wrapping onto its far side.
    const float fit = .5f * float(n) / float(std::max(display.width, display.height));
    const float region[2] = {float(display.width) * fit, float(display.height) * fit};
    g.scale[0] = region[0] / float(n);
    g.scale[1] = region[1] / float(n);

    const auto set = t.sets[slot];
    const VkDescriptorImageInfo images[bindingCount] = {
        {VK_NULL_HANDLE, t.a->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, t.b->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, t.k1->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, t.k2->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, t.result->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.edge, frame, layout},
        {g.border, t.b->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.border, g.source ? g.source->view : g.dummy->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g.masked ? g.mask->view : g.dummyMask->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.edge, g.masked ? sky.depth : g.dummy->view, VK_IMAGE_LAYOUT_GENERAL},
        {}};
    const VkDescriptorBufferInfo skyInfo{g.skyBuffers[slot], 0, sizeof(SkyUniform)};
    VkWriteDescriptorSet writes[bindingCount]{};
    for (uint32_t i = 0; i < bindingCount; ++i) {
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = set,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType = bindingType(i)};
      if (bindingType(i) == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
        writes[i].pBufferInfo = &skyInfo;
      else
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(g.device, bindingCount, writes, 0, nullptr);
    // The sky mask keeps the sun's disc, and a margin for its soft edge and
    // the upscaler's spread of it.
    auto &uniform = g.skyUniform(slot);
    float sunCosine = 2;
    if (g.masked) {
      std::memcpy(uniform.inverseCamera, sky.inverseCamera, sizeof(uniform.inverseCamera));
      const float length = std::sqrt(sky.sun[0] * sky.sun[0] + sky.sun[1] * sky.sun[1] + sky.sun[2] * sky.sun[2]);
      const float radius = (.75f * std::max(sky.sunDiameter, 0.f) + .05f) * 3.14159265f / 180;
      sunCosine = length > 0 ? std::cos(std::min(radius, 3.14159265f)) : 2.f;
      for (int i = 0; i < 3; ++i)
        uniform.sun[i] = length > 0 ? sky.sun[i] / length : 0.f;
      uniform.sun[3] = sunCosine;
      uniform.guides[0] = sky.guides.width;
      uniform.guides[1] = sky.guides.height;
    }

    constexpr float degrees = 3.14159265f / 180;
    const float size = std::clamp(options.size, .05f, 16.f);
    Push push{.n = n,
              .logN = logN,
              .steps = std::clamp(options.steps, 1u, 256u),
              .region = {region[0], region[1]},
              .display = {float(display.width), float(display.height)},
              .threshold = std::max(options.threshold, 0.f),
              .knee = std::clamp(options.knee, 0.f, 1.f),
              .limit = std::max(options.limit, 0.f),
              .contrast = std::clamp(options.contrast, .05f, 4.f),
              .blades = float(std::min(options.blades, 32u)),
              .roundness = std::clamp(options.roundness, 0.f, 1.f),
              .rotation = options.rotation * degrees,
              .vanes = float(std::min(options.vanes, 16u)),
              .vaneWidth = std::clamp(options.vaneWidth, 0.f, 1.f),
              .dust = std::clamp(options.dust, 0.f, 1.f),
              .seed = float(options.seed % 16777216u),
              .dispersion = std::clamp(options.dispersion, 0.f, 8.f),
              // The pattern's core spans the same fraction of the frame at
              // either grid size (convolution.comp, disperse).
              .patternPerKernel = 1024.f / float(n) / size,
              .aperture = float(n) / 4};
    const bool fromImage = g.source != nullptr;

    const KernelKey kernel{n,
                           options.blades,
                           options.vanes,
                           options.seed,
                           push.steps,
                           size,
                           push.contrast,
                           push.roundness,
                           options.rotation,
                           push.vaneWidth,
                           push.dust,
                           push.dispersion,
                           options.kernelPath,
                           options.kernelIsAperture};
    if (!g.kernelValid || !(g.kernel == kernel)) {
      gpu::GpuScope scope(command, "Convolution bloom kernel", n, n);
      const uint32_t groups = (n + 7) / 8;
      push.flags = fromImage && options.kernelIsAperture ? uint32_t(ApertureImage) : 0u;
      if (!fromImage || options.kernelIsAperture) {
        g.dispatch(command, Aperture, set, push, groups, groups);
        g.transform(command, set, push, 0);
        g.dispatch(command, Pattern, set, push, groups, groups);
      }
      push.flags = fromImage && !options.kernelIsAperture ? uint32_t(KernelImage) : 0u;
      g.dispatch(command, Disperse, set, push, groups, groups);
      g.transform(command, set, push, 0);
      g.dispatch(command, Split, set, push, groups, groups);
      g.kernel = kernel;
      g.kernelValid = true;
      g.frameValid = false;
    }
    const FrameKey key{
        frame,
        display.width,
        display.height,
        push.threshold,
        push.knee,
        push.limit,
        g.masked,
        {g.masked ? uniform.sun[0] : 0.f, g.masked ? uniform.sun[1] : 0.f, g.masked ? uniform.sun[2] : 0.f, sunCosine}};
    if (changed || !g.frameValid || !(g.frame == key)) {
      gpu::GpuScope scope(command, "Convolution bloom", n, n);
      const uint32_t groups = (n + 7) / 8;
      push.flags = 0;
      if (g.masked) {
        g.dispatch(command, Mask, set, push, (display.width + 7) / 8, (display.height + 7) / 8);
        push.flags = Masked;
      }
      g.dispatch(command, Prefilter, set, push, groups, groups);
      g.transform(command, set, push, 0);
      g.dispatch(command, Multiply, set, push, groups, groups);
      g.transform(command, set, push, Inverse | OnB | Resolve);
      g.frame = key;
      g.frameValid = true;
    }
    return true;
  }
} // namespace remix::postfx
