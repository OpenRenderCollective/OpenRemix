#include "postfx/lens_flare.h"
#include "platform/gpu_frames.h"
#include "platform/gpu_timers.h"
#include "postfx/lens.h"
#include "postfx/shaders/embedded.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <utility>
#include <vector>

namespace remix::postfx {
  namespace {
    constexpr float pi = 3.14159265f;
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
    struct Buffer {
      VkDevice device{};
      VkBuffer handle{};
      VkDeviceMemory memory{};
      VkDeviceSize size{}, bytes{};
      ~Buffer() {
        if (handle)
          vkDestroyBuffer(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    std::unique_ptr<Buffer> buffer(VkPhysicalDevice physical, VkDevice device, VkDeviceSize size,
                                   VkBufferUsageFlags usage,
                                   VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
      auto out = std::make_unique<Buffer>();
      out->device = device;
      out->size = size;
      VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
      check(vkCreateBuffer(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, out->handle, &requirements);
      out->bytes = requirements.size;
      VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                      .allocationSize = requirements.size,
                                      .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits, flags)};
      check(vkAllocateMemory(device, &allocation, nullptr, &out->memory));
      check(vkBindBufferMemory(device, out->handle, out->memory, 0));
      return out;
    }
    struct Target {
      VkDevice device{};
      VkImage image{};
      VkDeviceMemory memory{};
      VkImageView view{};
      VkFramebuffer framebuffer{};
      VkExtent2D size{};
      VkDeviceSize bytes{};
      ~Target() {
        if (framebuffer)
          vkDestroyFramebuffer(device, framebuffer, nullptr);
        if (view)
          vkDestroyImageView(device, view, nullptr);
        if (image)
          vkDestroyImage(device, image, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    constexpr VkFormat targetFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    std::unique_ptr<Target> target(VkPhysicalDevice physical, VkDevice device, VkRenderPass pass, VkExtent2D size) {
      auto out = std::make_unique<Target>();
      out->device = device;
      out->size = size;
      VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                             .imageType = VK_IMAGE_TYPE_2D,
                             .format = targetFormat,
                             .extent = {size.width, size.height, 1},
                             .mipLevels = 1,
                             .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
      check(vkCreateImage(device, &info, nullptr, &out->image));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, out->image, &requirements);
      out->bytes = requirements.size;
      VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(device, &allocation, nullptr, &out->memory));
      check(vkBindImageMemory(device, out->image, out->memory, 0));
      VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                 .image = out->image,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = targetFormat,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(device, &view, nullptr, &out->view));
      VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                          .renderPass = pass,
                                          .attachmentCount = 1,
                                          .pAttachments = &out->view,
                                          .width = size.width,
                                          .height = size.height,
                                          .layers = 1};
      check(vkCreateFramebuffer(device, &framebuffer, nullptr, &out->framebuffer));
      return out;
    }
    // Mirrored by shaders/lens_flare.glsl.
    struct Push {
      uint32_t display[2]{}, tile{}, grid{};
      float threshold{}, knee{}, limit{}, exposure{};
      uint32_t automatic{}, lights{};
      float attack{}, release{};
      uint32_t reset{};
      float blades{}, roundness{}, rotation{};
      float openness{}, pixel{};
      float target[2]{}, faintest{};
      uint32_t coarse{}, divisor{}, padding{};
      bool operator==(const Push &) const = default;
    };
    static_assert(sizeof(Push) == 96);
    constexpr uint32_t maxSlots = 8, maxCandidates = 512, maxTiles = 128 * 128;
    // Rays along each side of a ghost's grid (a multiple of 8), and the
    // wavelengths they are traced at; those between are interpolated.
    constexpr uint32_t grid = 32, wavelengths = 5;
    // The large ghosts' image is about this wide, whatever the display's size.
    constexpr uint32_t largeWidth = 640;
    constexpr uint32_t maxSlices = 16; // of the spectrum, between two wavelengths
    constexpr uint32_t maxMeshes = maxSlots * optics::maxGhosts * (wavelengths - 1) * maxSlices;
    constexpr VkDeviceSize lightBytes = 32, tileBytes = 32, rayBytes = 32;
    constexpr VkDeviceSize lightsBytes = 16 + lightBytes * (2 * maxSlots + maxCandidates);
    // The two draws' arguments, then a dispatch over the rays and one over the meshes.
    constexpr VkDeviceSize raysOffset = 2 * sizeof(VkDrawIndirectCommand);
    constexpr VkDeviceSize meshesOffset = raysOffset + sizeof(VkDispatchIndirectCommand);
    constexpr VkDeviceSize argumentBytes = meshesOffset + sizeof(VkDispatchIndirectCommand);
    // After exposure: so far below an 8-bit display's darkest step that the
    // hundred or more meshes left out together stay below it too.
    constexpr float faintest = 1.f / 65536;
    constexpr uint32_t colourAt = 2, normalizationAt = 9, surfacesAt = 16, mediaAt = 80, ghostsAt = 210,
                       ghostStride = 19;
    static_assert(colourAt + optics::maxWavelengths == normalizationAt &&
                  normalizationAt + optics::maxWavelengths == surfacesAt &&
                  surfacesAt + optics::maxSurfaces == mediaAt && mediaAt + 2 * (optics::maxSurfaces + 1) == ghostsAt &&
                  3 + optics::angleCount == ghostStride);
    using Table = std::vector<std::array<float, 4>>;
    Table pack(const optics::Model &m) {
      Table out(ghostsAt + m.ghosts.size() * ghostStride);
      out[0] = {m.focal, m.sensor, m.maxTangent, float(m.stop)};
      out[1] = {float(m.surfaces.size()), float(m.ghosts.size()), float(m.wavelengths), float(optics::angleCount)};
      for (uint32_t k = 0; k < m.wavelengths; ++k) {
        out[colourAt + k] = {m.colour[k][0], m.colour[k][1], m.colour[k][2], m.nanometres[k]};
        out[normalizationAt + k] = {m.normalization[k], m.coating};
        for (size_t i = 0; i <= m.surfaces.size(); ++i)
          out[mediaAt + 2 * i + k / 4][k % 4] = m.indices[k][i];
      }
      for (size_t i = 0; i < m.surfaces.size(); ++i)
        out[surfacesAt + i] = {m.surfaces[i].z, m.surfaces[i].radius, m.surfaces[i].semi, m.surfaces[i].coating};
      for (size_t g = 0; g < m.ghosts.size(); ++g) {
        const auto &ghost = m.ghosts[g];
        auto *at = &out[ghostsAt + g * ghostStride];
        at[0] = {float(ghost.first), float(ghost.second)};
        for (uint32_t k = 0; k < m.wavelengths; ++k)
          at[1 + k / 4][k % 4] = ghost.transmission[k];
        for (uint32_t a = 0; a < optics::angleCount; ++a)
          at[3 + a] = {ghost.bounds[a].x0, ghost.bounds[a].x1, ghost.bounds[a].y};
      }
      return out;
    }
    // What the lens's tables are made from.
    struct LensKey {
      uint32_t lens = 0;
      std::string path;
      optics::Settings settings;
      bool operator==(const LensKey &) const = default;
    };
    struct Made {
      Table table;
      std::string failure;
    };
    // Reads the prescription, finds its ghosts and packs them: tens of
    // milliseconds, on a thread of its own.
    Made make(const LensKey &key) {
      Made made;
      optics::Prescription lens = optics::builtin(key.lens);
      if (!key.path.empty()) {
        std::string error;
        std::ifstream file(std::filesystem::path(std::u8string(key.path.begin(), key.path.end())), std::ios::binary);
        if (!file) {
          error = "the file cannot be opened";
        } else {
          constexpr size_t most = 64 * 1024;
          std::string text(most + 1, '\0');
          file.read(text.data(), std::streamsize(text.size()));
          text.resize(size_t(file.gcount()));
          optics::Prescription read;
          if (text.size() > most)
            error = "the file is larger than 64 KiB";
          else if (optics::parse(text, read, error)) {
            if (optics::paraxial(read).focal > 0)
              lens = std::move(read);
            else
              error = "the lens forms no image behind it";
          }
        }
        if (!error.empty())
          made.failure = "Lens flare: cannot use " + key.path + " (" + error + "); using " + lens.name + ".";
      }
      std::string error;
      const auto model = optics::build(lens, key.settings, error);
      if (!error.empty())
        made.failure = "Lens flare: " + error + ".";
      else if (!model.ghosts.empty())
        made.table = pack(model);
      return made;
    }
    // The blades' opening as a fraction of the circle around it.
    float opening(float blades, float roundness) {
      if (blades < 3)
        return 1;
      const float half = pi / blades;
      constexpr int steps = 256;
      float sum = 0;
      for (int i = 0; i < steps; ++i) {
        const float offset = half * ((float(i) + .5f) / steps * 2 - 1);
        const float r = std::lerp(std::cos(half) / std::cos(offset), 1.f, roundness);
        sum += r * r;
      }
      return sum / steps;
    }
    // Resources a replacement left, until the frames that recorded them are done.
    struct Retired {
      std::unique_ptr<Buffer> buffer;
      std::unique_ptr<Target> target;
      uint32_t frames = 0;
    };
    enum Pass : uint32_t { Tiles, Peaks, Select, Trace, Density, Sort, PassCount };
    // 0 the frame, 1 the exposure, 2 tiles, 3 lights, 4 the indirect
    // arguments, 5 the lens, 6 rays, 7 the meshes to draw, 8 the large ghosts.
    constexpr uint32_t bindingCount = 9;
    constexpr VkShaderStageFlags allStages =
        VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorType bindingType(uint32_t binding) {
      return binding == 0 || binding == 8 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                          : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
  } // namespace

  struct LensFlare::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkRenderPass pass{};
    VkSampler edge{};
    VkDescriptorPool pool{};
    VkDescriptorSet sets[gpuFrameCount]{};
    VkPipeline compute[PassCount]{};
    VkPipeline draws[2]{}; // the ghosts; the large ones' image over the rest's
    VkDeviceSize maxRange = 0;
    std::unique_ptr<Buffer> tiles, lights, arguments, table, rays, meshList;
    std::unique_ptr<Target> image, large;
    std::vector<Retired> retired;
    std::future<Made> making;
    LensKey makingKey, key;
    bool keyValid = false, failed = false;
    bool frameValid = false, lightsValid = false; // the image is this frame's; the lights are its last one's
    uint32_t meshes = 0;                          // ghosts x wavelengths of `table`
    Push previous;
    VkImageView previousFrame{};
    std::chrono::steady_clock::time_point time{};
    std::string failure;
    ~Gpu() {
      if (making.valid())
        making.wait();
      for (auto pipeline : compute)
        if (pipeline)
          pipeline::destroyPipeline(device, pipeline, nullptr);
      for (auto pipeline : draws)
        if (pipeline)
          pipeline::destroyPipeline(device, pipeline, nullptr);
      if (pool)
        vkDestroyDescriptorPool(device, pool, nullptr);
      if (layout)
        pipeline::destroyPipelineLayout(device, layout, nullptr);
      if (setLayout)
        pipeline::destroyDescriptorSetLayout(device, setLayout, nullptr);
      // The targets' framebuffers name the pass.
      image.reset();
      large.reset();
      retired.clear();
      if (pass)
        pipeline::destroyRenderPass(device, pass, nullptr);
      if (edge)
        pipeline::destroySampler(device, edge, nullptr);
    }
    void retire(std::unique_ptr<Buffer> old) {
      if (old)
        retired.push_back({std::move(old), nullptr});
    }
    void retire(std::unique_ptr<Target> old) {
      if (old)
        retired.push_back({nullptr, std::move(old)});
    }
    void createLayout() {
      if (pool)
        return;
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      maxRange = properties.limits.maxStorageBufferRange;
      VkSamplerCreateInfo sampler{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR,
                                  .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
      check(pipeline::createSampler(device, &sampler, nullptr, &edge));
      VkDescriptorSetLayoutBinding bindings[bindingCount]{};
      for (uint32_t i = 0; i < bindingCount; ++i) {
        const bool drawn = i == 3 || i >= 5;
        bindings[i] = {i, bindingType(i), 1, drawn ? allStages : VkShaderStageFlags(VK_SHADER_STAGE_COMPUTE_BIT),
                       nullptr};
      }
      VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = bindingCount,
                                          .pBindings = bindings};
      check(pipeline::createDescriptorSetLayout(device, &set, nullptr, &setLayout));
      VkPushConstantRange push{allStages, 0, sizeof(Push)};
      VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .setLayoutCount = 1,
                                      .pSetLayouts = &setLayout,
                                      .pushConstantRangeCount = 1,
                                      .pPushConstantRanges = &push};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &layout));
      const VkAttachmentDescription attachment{.format = targetFormat,
                                               .samples = VK_SAMPLE_COUNT_1_BIT,
                                               .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                               .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                               .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                               .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
      const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      const VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                         .colorAttachmentCount = 1,
                                         .pColorAttachments = &reference};
      constexpr VkAccessFlags any = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      const VkSubpassDependency dependencies[] = {
          {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, any, any, 0},
          {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, any, 0}};
      VkRenderPassCreateInfo passInfo{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                      .attachmentCount = 1,
                                      .pAttachments = &attachment,
                                      .subpassCount = 1,
                                      .pSubpasses = &subpass,
                                      .dependencyCount = 2,
                                      .pDependencies = dependencies};
      check(pipeline::createRenderPass(device, &passInfo, nullptr, &pass));
      tiles = buffer(physical, device, tileBytes * maxTiles, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      lights =
          buffer(physical, device, lightsBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      arguments = buffer(physical, device, argumentBytes,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
      meshList = buffer(physical, device, VkDeviceSize(maxMeshes) * 2 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, gpuFrameCount * 2},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, gpuFrameCount * (bindingCount - 2)}};
      VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                          .maxSets = gpuFrameCount,
                                          .poolSizeCount = 2,
                                          .pPoolSizes = sizes};
      check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
      for (auto &s : sets) {
        VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                             .descriptorPool = pool,
                                             .descriptorSetCount = 1,
                                             .pSetLayouts = &setLayout};
        check(vkAllocateDescriptorSets(device, &allocate, &s));
      }
    }
    VkShaderModule shader(const uint32_t *code, size_t bytes, const char *name) {
      pipeline::nameCode(code, name);
      VkShaderModule module{};
      VkShaderModuleCreateInfo info{
          .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code};
      check(pipeline::createShaderModule(device, &info, nullptr, &module));
      return module;
    }
    // Whether a pipeline is made; VK_NOT_READY: it is compiling, ask again.
    static bool made(VkResult result) {
      if (result != VK_SUCCESS && result != VK_NOT_READY)
        throw result;
      return result == VK_SUCCESS;
    }
    bool createPipelines() {
      const uint32_t *code[] = {flareTilesShader, flarePeaksShader,   flareSelectShader,
                                flareTraceShader, flareDensityShader, flareSortShader};
      const size_t bytes[] = {sizeof(flareTilesShader), sizeof(flarePeaksShader),   sizeof(flareSelectShader),
                              sizeof(flareTraceShader), sizeof(flareDensityShader), sizeof(flareSortShader)};
      const char *names[] = {"lens flare tiles", "lens flare peaks",   "lens flare select",
                             "lens flare trace", "lens flare density", "lens flare sort"};
      bool ready = true;
      for (uint32_t i = 0; i < PassCount; ++i) {
        if (compute[i])
          continue;
        const auto module = shader(code[i], bytes[i], names[i]);
        VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                   .module = module,
                                                   .pName = "main"},
                                         .layout = layout};
        const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &compute[i]);
        pipeline::destroyShaderModule(device, module, nullptr);
        ready &= made(result);
      }
      const VkPipelineVertexInputStateCreateInfo input{.sType =
                                                           VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      const VkPipelineInputAssemblyStateCreateInfo assembly{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
          .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      const VkPipelineViewportStateCreateInfo viewport{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
      // A grid folded over itself shows both its sides.
      const VkPipelineRasterizationStateCreateInfo raster{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
          .polygonMode = VK_POLYGON_MODE_FILL,
          .cullMode = VK_CULL_MODE_NONE,
          .lineWidth = 1};
      const VkPipelineMultisampleStateCreateInfo multisample{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
          .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      // The pipeline service wants the state named, even unused.
      const VkPipelineDepthStencilStateCreateInfo depth{.sType =
                                                            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      const VkPipelineColorBlendAttachmentState add{
          .blendEnable = VK_TRUE,
          .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
          .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
          .colorBlendOp = VK_BLEND_OP_ADD,
          .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
          .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
          .alphaBlendOp = VK_BLEND_OP_ADD,
          .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
      const VkPipelineColorBlendStateCreateInfo blending{.sType =
                                                             VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                         .attachmentCount = 1,
                                                         .pAttachments = &add};
      const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                     .dynamicStateCount = 2,
                                                     .pDynamicStates = dynamics};
      const uint32_t *drawn[2][2] = {{flareVertShader, flareFragShader}, {flareLargeVertShader, flareLargeFragShader}};
      const size_t drawnBytes[2][2] = {{sizeof(flareVertShader), sizeof(flareFragShader)},
                                       {sizeof(flareLargeVertShader), sizeof(flareLargeFragShader)}};
      const char *drawnNames[2][2] = {{"lens flare vertex", "lens flare fragment"},
                                      {"lens flare large vertex", "lens flare large fragment"}};
      for (uint32_t i = 0; i < 2; ++i) {
        if (draws[i])
          continue;
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (uint32_t s = 0; s < 2; ++s)
          stages[s] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                       .stage = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                       .module = shader(drawn[i][s], drawnBytes[i][s], drawnNames[i][s]),
                       .pName = "main"};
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
        const auto result = pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &draws[i]);
        for (const auto &stage : stages)
          pipeline::destroyShaderModule(device, stage.module, nullptr);
        ready &= made(result);
      }
      return ready;
    }
    // Starts making the lens if the settings ask for another, and takes one
    // that is made. The last one is used until then.
    void updateLens(VkCommandBuffer command, const LensKey &wanted) {
      if (making.valid() && making.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const auto result = making.get();
        key = makingKey;
        keyValid = true;
        failure = result.failure;
        retire(std::move(table));
        frameValid = false;
        if (!result.table.empty()) {
          const VkDeviceSize bytes = result.table.size() * sizeof(result.table[0]);
          auto upload = buffer(physical, device, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
          void *mapped{};
          check(vkMapMemory(device, upload->memory, 0, bytes, 0, &mapped));
          std::memcpy(mapped, result.table.data(), bytes);
          vkUnmapMemory(device, upload->memory);
          table =
              buffer(physical, device, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
          const VkBufferCopy copy{0, 0, bytes};
          vkCmdCopyBuffer(command, upload->handle, table->handle, 1, &copy);
          retire(std::move(upload));
          meshes = uint32_t(result.table[1][1]) * uint32_t(result.table[1][2]);
        }
      }
      if (!making.valid() && (!keyValid || !(key == wanted))) {
        makingKey = wanted;
        making = std::async(std::launch::async, [wanted] { return make(wanted); });
      }
    }
    void bind(uint32_t slot, const Frame &frame) {
      const VkDescriptorImageInfo source{edge, frame.view, frame.layout};
      const VkDescriptorImageInfo coarse{edge, large->view, VK_IMAGE_LAYOUT_GENERAL};
      const VkDescriptorBufferInfo buffers[bindingCount] = {{},
                                                            {frame.exposureState, 0, 16},
                                                            {tiles->handle, 0, VK_WHOLE_SIZE},
                                                            {lights->handle, 0, VK_WHOLE_SIZE},
                                                            {arguments->handle, 0, VK_WHOLE_SIZE},
                                                            {table->handle, 0, VK_WHOLE_SIZE},
                                                            {rays->handle, 0, VK_WHOLE_SIZE},
                                                            {meshList->handle, 0, VK_WHOLE_SIZE},
                                                            {}};
      VkWriteDescriptorSet writes[bindingCount]{};
      for (uint32_t i = 0; i < bindingCount; ++i) {
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstSet = sets[slot],
                     .dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = bindingType(i)};
        if (bindingType(i) == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
          writes[i].pBufferInfo = &buffers[i];
        else
          writes[i].pImageInfo = i ? &coarse : &source;
      }
      vkUpdateDescriptorSets(device, bindingCount, writes, 0, nullptr);
    }
  };

  LensFlare::LensFlare(VkPhysicalDevice physical, VkDevice device) : m_gpu(std::make_unique<Gpu>()) {
    m_gpu->physical = physical;
    m_gpu->device = device;
  }
  LensFlare::~LensFlare() = default;
  VkImageView LensFlare::output() const { return m_gpu->image ? m_gpu->image->view : VK_NULL_HANDLE; }
  VkImage LensFlare::outputImage() const { return m_gpu->image ? m_gpu->image->image : VK_NULL_HANDLE; }
  VkExtent2D LensFlare::outputSize() const { return m_gpu->image ? m_gpu->image->size : VkExtent2D{}; }
  const std::string &LensFlare::failure() const { return m_gpu->failure; }
  uint64_t LensFlare::memoryBytes() const {
    const auto &g = *m_gpu;
    uint64_t sum = (g.image ? g.image->bytes : 0) + (g.large ? g.large->bytes : 0);
    for (const auto *b :
         {g.tiles.get(), g.lights.get(), g.arguments.get(), g.table.get(), g.rays.get(), g.meshList.get()})
      sum += b ? b->bytes : 0;
    return sum;
  }

  bool LensFlare::record(VkCommandBuffer command, uint32_t slot, const Frame &frame, const LensFlareOptions &options,
                         bool changed) {
    auto &g = *m_gpu;
    for (auto &old : g.retired)
      ++old.frames;
    std::erase_if(g.retired, [](const Retired &old) { return old.frames > gpuFrameCount + 1; });
    if (g.failed || slot >= gpuFrameCount || !frame.view || !frame.exposureState || !frame.display.width ||
        !frame.display.height)
      return false;
    const uint32_t larger = std::max(frame.display.width, frame.display.height);
    const uint32_t largeDivisor = std::max((larger + largeWidth / 2) / largeWidth, 2u);
    const uint32_t lightCount = std::clamp(options.lights, 1u, maxSlots);
    const VkExtent2D size = frame.display;
    try {
      g.createLayout();
      const bool ready = g.createPipelines();
      // No more ghosts than one binding holds the rays of.
      const VkDeviceSize meshBytes = rayBytes * grid * grid;
      const auto fits =
          uint32_t(std::min<VkDeviceSize>(g.maxRange / (meshBytes * lightCount * wavelengths), optics::maxGhosts));
      g.updateLens(command, {options.path.empty() ? std::min(options.lens, optics::builtinCount - 1) : 0u,
                             options.path,
                             {.coating = std::clamp(options.coating, 0.f, 1.f),
                              .coatingWavelength = std::clamp(options.coatingWavelength, 380.f, 780.f),
                              .coatingVariation = std::clamp(options.coatingVariation, 0.f, .5f),
                              .dispersion = std::clamp(options.dispersion, 0.f, 8.f),
                              .stop = std::clamp(options.stop, .5f, 64.f),
                              .ghosts = std::clamp(options.ghosts, 1u, std::max(fits, 1u)),
                              .wavelengths = wavelengths}});
      if (!ready || !g.table)
        return false;
      if (!g.image || g.image->size.width != size.width || g.image->size.height != size.height) {
        g.retire(std::move(g.image));
        g.retire(std::move(g.large));
        g.image = target(g.physical, g.device, g.pass, size);
        g.large =
            target(g.physical, g.device, g.pass,
                   {(size.width + largeDivisor - 1) / largeDivisor, (size.height + largeDivisor - 1) / largeDivisor});
        g.frameValid = g.lightsValid = false;
      }
      const VkDeviceSize rayBuffer = meshBytes * g.meshes * lightCount;
      if (!g.rays || g.rays->size != rayBuffer) {
        g.retire(std::move(g.rays));
        g.rays = buffer(g.physical, g.device, rayBuffer, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        g.frameValid = false;
      }
    } catch (VkResult) {
      if (g.failure.empty())
        g.failure = "Lens flare: the device could not make the pass.";
      g.failed = true;
      return false;
    }
    const float blades = options.blades < 3 ? 0.f : float(std::min(options.blades, 32u));
    const float roundness = std::clamp(options.roundness, 0.f, 1.f);
    Push push{.display = {frame.display.width, frame.display.height},
              .tile = std::max((larger + 127) / 128, 2u),
              .grid = grid,
              .threshold = std::max(options.threshold, 0.f),
              .knee = .5f,
              .limit = std::max(options.limit, 0.f),
              .exposure = std::max(frame.exposure, 0.f),
              .automatic = uint32_t(frame.automatic),
              .lights = lightCount,
              .blades = blades,
              .roundness = roundness,
              .rotation = options.rotation * pi / 180,
              .openness = opening(blades, roundness),
              .pixel = optics::sensorWidth / float(larger),
              .target = {float(size.width), float(size.height)},
              // Compared with a ghost's radiance times the automatic exposure.
              .faintest = faintest / std::max(std::max(frame.exposure, 0.f) * options.intensity, 1e-20f),
              .divisor = largeDivisor};
    if (!changed && g.frameValid && push == g.previous && frame.view == g.previousFrame)
      return true;
    g.previous = push;
    g.previousFrame = frame.view;
    // Lights brighten within a frame or two (a muzzle flash lasts no longer)
    // and fade more slowly.
    const auto now = std::chrono::steady_clock::now();
    const float seconds = frame.seconds >= 0 ? frame.seconds : std::chrono::duration<float>(now - g.time).count();
    g.time = now;
    push.attack = 1 - std::exp(-std::clamp(seconds, 0.f, 10.f) / .02f);
    push.release = 1 - std::exp(-std::clamp(seconds, 0.f, 10.f) / .1f);
    push.reset = uint32_t(frame.reset || !g.lightsValid);

    g.bind(slot, frame);
    const auto set = g.sets[slot];
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(command, g.layout, allStages, 0, sizeof(push), &push);
    barrier(command);
    {
      gpu::GpuScope scope(command, "Lens flare lights", frame.display);
      const uint32_t tiles[2] = {(push.display[0] + push.tile - 1) / push.tile,
                                 (push.display[1] + push.tile - 1) / push.tile};
      vkCmdFillBuffer(command, g.lights->handle, 0, 16, 0); // the counts
      barrier(command);
      for (const auto pass : {Tiles, Peaks, Select}) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.compute[pass]);
        vkCmdDispatch(command, pass == Select ? 1 : (tiles[0] + 7) / 8, pass == Select ? 1 : (tiles[1] + 7) / 8, 1);
        barrier(command);
      }
    }
    {
      gpu::GpuScope scope(command, "Lens flare rays", g.meshes * lightCount, grid * grid);
      for (const auto pass : {Trace, Density, Sort}) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.compute[pass]);
        vkCmdDispatchIndirect(command, g.arguments->handle, pass == Sort ? meshesOffset : raysOffset);
        barrier(command);
      }
    }
    {
      gpu::GpuScope scope(command, "Lens flare ghosts", size);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &set, 0, nullptr);
      // The large ghosts in a smaller image; then the rest, over them.
      for (const bool coarse : {true, false}) {
        const auto &into = coarse ? *g.large : *g.image;
        push.coarse = coarse;
        vkCmdPushConstants(command, g.layout, allStages, 0, sizeof(push), &push);
        const VkClearValue black{};
        const VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                          .renderPass = g.pass,
                                          .framebuffer = into.framebuffer,
                                          .renderArea = {{0, 0}, into.size},
                                          .clearValueCount = 1,
                                          .pClearValues = &black};
        vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport viewport{0, 0, float(into.size.width), float(into.size.height), 0, 1};
        const VkRect2D scissor{{0, 0}, into.size};
        vkCmdSetViewport(command, 0, 1, &viewport);
        vkCmdSetScissor(command, 0, 1, &scissor);
        if (!coarse) {
          vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.draws[1]);
          vkCmdDraw(command, 3, 1, 0, 0);
        }
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.draws[0]);
        vkCmdDrawIndirect(command, g.arguments->handle, coarse ? sizeof(VkDrawIndirectCommand) : 0, 1, 0);
        vkCmdEndRenderPass(command);
        barrier(command);
      }
    }
    g.frameValid = g.lightsValid = true;
    return true;
  }
} // namespace remix::postfx
