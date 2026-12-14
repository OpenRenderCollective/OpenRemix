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
    struct Buffer {
      VkDevice device{};
      VkBuffer handle{};
      VkDeviceMemory memory{};
      VkDeviceSize bytes{};
      ~Buffer() {
        if (handle)
          vkDestroyBuffer(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    std::unique_ptr<Buffer> buffer(VkPhysicalDevice physical, VkDevice device, VkDeviceSize bytes) {
      auto out = std::make_unique<Buffer>();
      out->device = device;
      VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = bytes,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      check(vkCreateBuffer(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, out->handle, &requirements);
      out->bytes = requirements.size;
      VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(device, &allocation, nullptr, &out->memory));
      check(vkBindBufferMemory(device, out->handle, out->memory, 0));
      return out;
    }
    // Mirrored by shaders/convolution.comp.
    struct Push {
      uint32_t n{}, logN{}, flags{}, steps{};
      float region[2]{}, display[2]{};
      float threshold{}, knee{}, limit{}, contrast{};
      float blades{}, roundness{}, rotation{}, vanes{};
      float vaneWidth{}, dust{}, seed{}, dispersion{};
      float patternPerKernel{}, aperture{};
      uint32_t rows{}, columns{};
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
      ApertureSource = 1,
      KernelSource = 2,
      ApertureImage = 4,
      KernelImage = 8,
      Masked = 16,
      PatternMode = 32,
      KernelMode = 64,
      RealKernel = 128
    };
    enum Pass : uint32_t { Rows, Columns, Normalize, RowsInverse, Mask, Prefilter, PassCount };
    // 0 the result, 1 the frame, 2-3 the pattern (storage, sampler), 4 the
    // source image, 5 the mask, 6 the sky's depth, 7 the sky's uniform, 8-11
    // the spectra, the kernel's and the twiddles (storage buffers), 12 the
    // prefiltered frame.
    constexpr uint32_t bindingCount = 13;
    VkDescriptorType bindingType(uint32_t binding) {
      switch (binding) {
      case 0:
      case 2:
      case 5:
      case 12:
        return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      case 7:
        return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      default:
        return binding >= 8 && binding <= 11 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      }
    }
    // The grid's resources, and the sets that name them.
    struct Targets {
      VkDevice device{};
      uint32_t n = 0;
      bool whole = false;
      std::unique_ptr<Image> result, pattern, prefiltered;
      std::unique_ptr<Buffer> rg, blue, kernel, twiddles;
      std::unique_ptr<Staging> twiddleUpload;
      VkDescriptorPool pool{};
      VkDescriptorSet sets[gpuFrameCount]{};
      bool initialized = false;
      ~Targets() {
        if (pool)
          vkDestroyDescriptorPool(device, pool, nullptr);
      }
      uint64_t bytes() const {
        return result->bytes + pattern->bytes + prefiltered->bytes + rg->bytes + blue->bytes + kernel->bytes +
               twiddles->bytes;
      }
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
    // The grid sizes: 512, 1024, 2048 (ConvolutionOptions::quality).
    constexpr uint32_t gridCount = 3;
    uint32_t gridIndex(uint32_t n) { return n >= 2048 ? 2 : n >= 1024 ? 1 : 0; }
  } // namespace

  struct Convolution::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    // A set for each grid size: the transforms' line is n long (a
    // specialization constant).
    VkPipeline pipelines[gridCount][PassCount]{};
    VkSampler edge{}, border{};
    uint32_t sharedBytes = 0;
    std::unique_ptr<Targets> targets;
    std::unique_ptr<Image> dummy, source;
    // The sky mask at the frame's size, and a 1 x 1 stand-in while it is off.
    std::unique_ptr<Image> mask, dummyMask;
    bool masked = false, whole = false;
    std::unique_ptr<Staging> upload; // the source's pixels, until recorded
    // The sky mask's uniform, one per submission slot (host-visible).
    VkBuffer skyBuffers[gpuFrameCount]{};
    VkDeviceMemory skyMemory{};
    SkyUniform *skyMapped{};
    VkDeviceSize skyStride = 0;
    std::vector<Retired> retired;
    std::string loadedPath, failure, gridNote, reported;
    bool loadedAperture = true, failed = false, dummyReady = false;
    bool kernelValid = false, frameValid = false, realKernel = true;
    KernelKey kernel;
    FrameKey frame;
    float scale[2]{};
    ~Gpu() {
      for (auto &set : pipelines)
        for (auto pipeline : set)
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
      // The transforms' workgroup: n/8 threads over a line of n vec4 (16 KiB
      // at n = 1024, 32 KiB at 2048).
      sharedBytes = properties.limits.maxComputeSharedMemorySize;
      if (properties.limits.maxComputeWorkGroupInvocations < 256 ||
          properties.limits.maxComputeWorkGroupSize[0] < 256 || sharedBytes < 1024 * 16) {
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
    SkyUniform &skyUniform(uint32_t slot) {
      return *reinterpret_cast<SkyUniform *>(reinterpret_cast<char *>(skyMapped) + skyStride * slot);
    }
    // False while a pipeline is still compiling: the next frame asks again.
    bool createPipelines(uint32_t n) {
      const uint32_t *code[] = {convRowsShader,         convColumnsShader, convNormalizeShader,
                                convRowsInverseShader, convMaskShader,    convPrefilterShader};
      const size_t bytes[] = {sizeof(convRowsShader),        sizeof(convColumnsShader), sizeof(convNormalizeShader),
                              sizeof(convRowsInverseShader), sizeof(convMaskShader),    sizeof(convPrefilterShader)};
      const char *names[] = {"convolution bloom rows",         "convolution bloom columns",
                             "convolution bloom normalize",    "convolution bloom rows inverse",
                             "convolution bloom sky mask",     "convolution bloom prefilter"};
      // The transforms' line length, and their threads: n/8, eight values each.
      const uint32_t constants[2] = {n, n / 8};
      const VkSpecializationMapEntry entries[2] = {{0, 0, sizeof(uint32_t)}, {1, sizeof(uint32_t), sizeof(uint32_t)}};
      const VkSpecializationInfo specialization{2, entries, sizeof(constants), constants};
      auto &set = pipelines[gridIndex(n)];
      bool ready = true;
      for (uint32_t i = 0; i < PassCount; ++i) {
        if (set[i])
          continue;
        pipeline::nameCode(code[i], names[i]);
        VkShaderModule module{};
        VkShaderModuleCreateInfo moduleInfo{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes[i], .pCode = code[i]};
        check(pipeline::createShaderModule(device, &moduleInfo, nullptr, &module));
        const bool transform = i == Rows || i == Columns || i == RowsInverse;
        VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                   .module = module,
                                                   .pName = "main",
                                                   .pSpecializationInfo = transform ? &specialization : nullptr},
                                         .layout = layout};
        VkPipeline created{};
        const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
        pipeline::destroyShaderModule(device, module, nullptr);
        if (result == VK_SUCCESS) {
          set[i] = created;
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
    // Rows of n/2 + 2 spectrum entries (the last padding, so columns pair up).
    static VkDeviceSize entries(uint32_t n) { return VkDeviceSize(n) * (n / 2 + 2); }
    void createTargets(uint32_t n, bool wholeGrid) {
      auto next = std::make_unique<Targets>();
      next->device = device;
      next->n = n;
      next->whole = wholeGrid;
      const uint32_t side = wholeGrid ? n : n / 2 + 2;
      next->result = image(physical, device, {side, side}, VK_FORMAT_R16G16B16A16_SFLOAT);
      next->pattern = image(physical, device, {n, n}, VK_FORMAT_R32_SFLOAT);
      next->prefiltered = image(physical, device, {n / 2 + 2, n / 2 + 2}, VK_FORMAT_R32G32B32A32_SFLOAT);
      next->rg = buffer(physical, device, entries(n) * 16);
      next->blue = buffer(physical, device, entries(n) * 8);
      next->kernel = buffer(physical, device, entries(n) * 24);
      next->twiddles = buffer(physical, device, VkDeviceSize(n) * 8);
      std::vector<float> twiddles(2 * n);
      for (uint32_t m = 0; m < n; ++m) {
        const double angle = -2 * 3.14159265358979323846 * double(m) / double(n);
        twiddles[2 * m] = float(std::cos(angle));
        twiddles[2 * m + 1] = float(std::sin(angle));
      }
      next->twiddleUpload = staging(physical, device, twiddles.data(), twiddles.size() * sizeof(float));
      VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gpuFrameCount * 4},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, gpuFrameCount * 4},
                                      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, gpuFrameCount},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, gpuFrameCount * 4}};
      VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .maxSets = gpuFrameCount,
                                      .poolSizeCount = 4,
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
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[gridIndex(push.n)][pass]);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(command, x, y, 1);
      barrier(command);
    }
  };

  Convolution::Convolution(VkPhysicalDevice physical, VkDevice device) : m_gpu(std::make_unique<Gpu>()) {
    m_gpu->physical = physical;
    m_gpu->device = device;
  }
  Convolution::~Convolution() = default;

  VkImageView Convolution::output() const { return m_gpu->targets ? m_gpu->targets->result->view : VK_NULL_HANDLE; }
  VkImage Convolution::outputImage() const { return m_gpu->targets ? m_gpu->targets->result->handle : VK_NULL_HANDLE; }
  VkExtent2D Convolution::outputSize() const { return m_gpu->targets ? m_gpu->targets->result->size : VkExtent2D{}; }
  void Convolution::wholeGrid(bool whole) { m_gpu->whole = whole; }
  uint32_t Convolution::gridSize() const { return m_gpu->targets ? m_gpu->targets->n : 0; }
  VkImageView Convolution::mask() const { return m_gpu->masked && m_gpu->mask ? m_gpu->mask->view : VK_NULL_HANDLE; }
  float Convolution::uvScale(int axis) const { return m_gpu->scale[axis & 1]; }
  uint64_t Convolution::memoryBytes() const {
    const auto &g = *m_gpu;
    return (g.targets ? g.targets->bytes() : 0) + (g.source ? g.source->bytes : 0) + (g.mask ? g.mask->bytes : 0);
  }
  const std::string &Convolution::failure() const { return m_gpu->reported; }

  bool Convolution::record(VkCommandBuffer command, uint32_t slot, VkImageView frame, VkImageLayout layout,
                           VkExtent2D display, const ConvolutionOptions &options, bool changed, const SkyMask &sky) {
    auto &g = *m_gpu;
    for (auto &old : g.retired)
      ++old.frames;
    std::erase_if(g.retired, [](const Retired &old) { return old.frames > gpuFrameCount + 1; });
    if (g.failed || slot >= gpuFrameCount || !frame || !display.width || !display.height)
      return false;
    uint32_t n = options.quality >= 2 ? 2048 : options.quality == 1 ? 1024 : 512;
    try {
      g.createLayout();
      g.gridNote.clear();
      if (n * 16 > g.sharedBytes) {
        n = 1024;
        g.gridNote = "Convolution bloom: the 2048 grid needs 32 KiB of shared memory; using 1024.";
      }
      const bool ready = g.createPipelines(n);
      g.reported = g.failure.empty() ? g.gridNote : g.failure;
      if (!ready)
        return false;
      if (!g.targets || g.targets->n != n || g.targets->whole != g.whole)
        g.createTargets(n, g.whole);
      g.loadSource(options.kernelPath, options.kernelIsAperture);
      g.reported = g.failure.empty() ? g.gridNote : g.failure;
      g.masked = options.skyMask && sky.depth && sky.guides.width && sky.guides.height;
      if (g.masked && (!g.mask || g.mask->size.width != display.width || g.mask->size.height != display.height)) {
        g.retire(nullptr, std::move(g.mask), nullptr);
        g.mask = image(g.physical, g.device, display, VK_FORMAT_R32_SFLOAT);
        toGeneral(command, g.mask->handle);
      }
    } catch (VkResult) {
      g.reported = g.failure;
      g.failed = true;
      return false;
    }
    const uint32_t logN = n >= 2048 ? 11 : n >= 1024 ? 10 : 9;
    auto &t = *g.targets;
    if (!t.initialized) {
      toGeneral(command, t.result->handle);
      toGeneral(command, t.pattern->handle);
      toGeneral(command, t.prefiltered->handle);
      // The spectra's padding column stays zero; the rest is written before
      // it is read.
      for (auto *b : {t.rg.get(), t.blue.get(), t.kernel.get()})
        vkCmdFillBuffer(command, b->handle, 0, VK_WHOLE_SIZE, 0);
      const VkBufferCopy copy{0, 0, VkDeviceSize(n) * 8};
      vkCmdCopyBuffer(command, t.twiddleUpload->handle, t.twiddles->handle, 1, &copy);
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
    // whole frame without wrapping onto its far side. Only its rows (and a
    // margin for the composite's bicubic taps) are transformed back.
    const float fit = .5f * float(n) / float(std::max(display.width, display.height));
    const float region[2] = {float(display.width) * fit, float(display.height) * fit};
    const uint32_t rows = t.whole ? n : std::min(n, uint32_t(std::ceil(region[1])) + 2);
    const uint32_t columns = t.whole ? n : std::min(n, uint32_t(std::ceil(region[0])) + 2);
    g.scale[0] = region[0] / float(t.result->size.width);
    g.scale[1] = region[1] / float(t.result->size.height);

    const auto set = t.sets[slot];
    const VkDescriptorImageInfo images[bindingCount] = {
        {VK_NULL_HANDLE, t.result->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.edge, frame, layout},
        {VK_NULL_HANDLE, t.pattern->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.border, t.pattern->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.border, g.source ? g.source->view : g.dummy->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g.masked ? g.mask->view : g.dummyMask->view, VK_IMAGE_LAYOUT_GENERAL},
        {g.edge, g.masked ? sky.depth : g.dummy->view, VK_IMAGE_LAYOUT_GENERAL},
        {},
        {},
        {},
        {},
        {},
        {VK_NULL_HANDLE, t.prefiltered->view, VK_IMAGE_LAYOUT_GENERAL}};
    const VkDescriptorBufferInfo buffers[bindingCount] = {{},
                                                          {},
                                                          {},
                                                          {},
                                                          {},
                                                          {},
                                                          {},
                                                          {g.skyBuffers[slot], 0, sizeof(SkyUniform)},
                                                          {t.rg->handle, 0, VK_WHOLE_SIZE},
                                                          {t.blue->handle, 0, VK_WHOLE_SIZE},
                                                          {t.kernel->handle, 0, VK_WHOLE_SIZE},
                                                          {t.twiddles->handle, 0, VK_WHOLE_SIZE},
                                                          {}};
    VkWriteDescriptorSet writes[bindingCount]{};
    for (uint32_t i = 0; i < bindingCount; ++i) {
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = set,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType = bindingType(i)};
      if (i >= 7 && i <= 11)
        writes[i].pBufferInfo = &buffers[i];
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
              // every grid size (convolution.comp, kernelTexel).
              .patternPerKernel = 1024.f / float(n) / size,
              .aperture = float(n) / 4,
              .rows = rows,
              .columns = columns};
    const bool fromImage = g.source != nullptr;
    // A workgroup a column pair: n/2 + 2 columns.
    const uint32_t pairs = n / 4 + 1;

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
      if (!fromImage || options.kernelIsAperture) {
        push.flags = ApertureSource | (fromImage ? uint32_t(ApertureImage) : 0u);
        g.dispatch(command, Rows, set, push, n, 1);
        push.flags = PatternMode;
        g.dispatch(command, Columns, set, push, pairs, 1);
      }
      push.flags = KernelSource | (fromImage && !options.kernelIsAperture ? uint32_t(KernelImage) : 0u);
      g.dispatch(command, Rows, set, push, n, 1);
      push.flags = KernelMode;
      g.dispatch(command, Columns, set, push, pairs, 1);
      // An aperture's pattern is point-symmetric: its spectrum is real.
      g.realKernel = !fromImage || options.kernelIsAperture;
      push.flags = g.realKernel ? uint32_t(RealKernel) : 0u;
      g.dispatch(command, Normalize, set, push, (n / 2 + 2 + 7) / 8, (n + 7) / 8);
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
      push.flags = 0;
      if (g.masked) {
        g.dispatch(command, Mask, set, push, (display.width + 7) / 8, (display.height + 7) / 8);
        push.flags = Masked;
      }
      const uint32_t side = n / 2 + 2;
      g.dispatch(command, Prefilter, set, push, (std::min(columns, side) + 7) / 8, (std::min(rows, side) + 7) / 8);
      push.flags = 0;
      g.dispatch(command, Rows, set, push, rows, 1);
      push.flags = g.realKernel ? uint32_t(RealKernel) : 0u;
      g.dispatch(command, Columns, set, push, pairs, 1);
      g.dispatch(command, RowsInverse, set, push, rows, 1);
      g.frame = key;
      g.frameValid = true;
    }
    return true;
  }
} // namespace remix::postfx
