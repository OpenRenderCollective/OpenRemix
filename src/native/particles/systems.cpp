#include "particles/systems.h"
#include "particles/gpu.h"
#include "particles/shaders/embedded.h"
#include "platform/gpu_frames.h"
#include "platform/gpu_timers.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace remix::particles {
  using namespace detail;
  namespace {
    // particles/shaders/systems.glsl SystemFrame, std430.
    struct GpuFrame {
      float viewProjection[16];
      float camera[4], right[4], up[4], forward[4], worldUp[4], ambient[4], cellEye[4];
      uint32_t cells[4];
      float depthScale[4];
      uint32_t counts[4], display[4];
      float grid[4];
    };
    static_assert(sizeof(GpuFrame) == 256);
    struct ReflectPush {
      float inverseCamera[16];
      float eye[4], forward[4], grid[4], jitter[4];
    };
    static_assert(sizeof(ReflectPush) == 128);
    // systems.comp: State, Buckets, Splat, gridSize.
    constexpr VkDeviceSize stateBytes = 80, dispatchOffset = 16, drawOffset = 32, boundsOffset = 48;
    constexpr VkDeviceSize bucketBytes = (8192 + 64) * 4;
    constexpr uint32_t gridAcross = 64, gridUp = 32;
    constexpr VkDeviceSize splatBytes = VkDeviceSize(gridAcross) * gridUp * gridAcross * 16;
    constexpr float gridCellMeters = 1.5f;
    constexpr uint32_t sprites = 32;
    constexpr VkDeviceSize frameBytes = sizeof(GpuFrame) + sizeof(scene::ParticleSystem) * scene::maxParticleSystems;
    constexpr VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    // systems_reflect.comp's images: written ones and the mirrors' integers as
    // storage, the others sampled, whatever their format.
    constexpr VkDescriptorType reflectImageType(uint32_t binding) {
      return binding == 1 || binding == 5 || binding == 7 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                          : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
  } // namespace

  struct Systems::Gpu {
    VkPhysicalDevice physical;
    VkDevice device;
    enum Stage { Simulate, Birth, Finish, Place, Resolve, Reflect, StageCount };
    VkPipeline compute[StageCount] = {};
    VkShaderModule modules[StageCount + 2] = {};
    VkDescriptorSetLayout poolLayout = VK_NULL_HANDLE, drawLayout = VK_NULL_HANDLE, reflectLayout = VK_NULL_HANDLE;
    VkPipelineLayout computeLayout = VK_NULL_HANDLE, drawPipelineLayout = VK_NULL_HANDLE,
                     reflectPipelineLayout = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipeline drawPipeline = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    std::unique_ptr<Buffer> particles[2], state, order, buckets, splat;
    uint32_t capacity = 0;
    bool empty = true; // the pool starts over
    uint32_t parity = 0;
    double clock = 0;
    // The reflection grid, and where it was and how exposed when last filled.
    VkImage grid = VK_NULL_HANDLE;
    VkImageView gridView = VK_NULL_HANDLE;
    VkDeviceMemory gridMemory = VK_NULL_HANDLE;
    bool gridReady = false, gridFilled = false;
    float gridOrigin[4] = {}, gridExposure = 1;
    uint32_t gridUpAxis = 1;
    struct Slot {
      std::unique_ptr<Buffer> frame, births, readback;
      VkDescriptorPool pool = VK_NULL_HANDLE;
      bool submitted = false;
    } slots[gpuFrameCount];
    uint32_t slot = 0;
    VkDescriptorSet poolSet = VK_NULL_HANDLE;
    std::vector<VkDescriptorImageInfo> textures;
    bool drawn = false;

    ~Gpu();
    void createLayouts();
    VkShaderModule module(uint32_t index, const uint32_t *words, size_t bytes);
    bool prepareCompute(Stage stage);
    bool preparePipelines(VkRenderPass target, bool reflections);
    void ensurePool(uint32_t size);
    void ensureGrid(VkCommandBuffer command);
  };

  Systems::Gpu::~Gpu() {
    for (auto p : compute)
      if (p)
        pipeline::destroyPipeline(device, p, nullptr);
    if (drawPipeline)
      pipeline::destroyPipeline(device, drawPipeline, nullptr);
    for (auto shader : modules)
      if (shader)
        pipeline::destroyShaderModule(device, shader, nullptr);
    for (auto layout : {computeLayout, drawPipelineLayout, reflectPipelineLayout})
      if (layout)
        pipeline::destroyPipelineLayout(device, layout, nullptr);
    for (auto layout : {poolLayout, drawLayout, reflectLayout})
      if (layout)
        pipeline::destroyDescriptorSetLayout(device, layout, nullptr);
    if (sampler)
      pipeline::destroySampler(device, sampler, nullptr);
    for (auto &s : slots)
      if (s.pool)
        vkDestroyDescriptorPool(device, s.pool, nullptr);
    if (gridView)
      vkDestroyImageView(device, gridView, nullptr);
    if (grid)
      vkDestroyImage(device, grid, nullptr);
    if (gridMemory)
      vkFreeMemory(device, gridMemory, nullptr);
  }

  void Systems::Gpu::createLayouts() {
    const auto setLayout = [&](const std::vector<VkDescriptorSetLayoutBinding> &bindings, VkDescriptorSetLayout &out) {
      const VkDescriptorSetLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                 .bindingCount = uint32_t(bindings.size()),
                                                 .pBindings = bindings.data()};
      check(pipeline::createDescriptorSetLayout(device, &info, nullptr, &out));
    };
    const auto pipelineLayout = [&](std::vector<VkDescriptorSetLayout> sets, uint32_t push, VkPipelineLayout &out) {
      const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
      const VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                            .setLayoutCount = uint32_t(sets.size()),
                                            .pSetLayouts = sets.data(),
                                            .pushConstantRangeCount = push ? 1u : 0u,
                                            .pPushConstantRanges = &range};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &out));
    };
    constexpr auto computeStage = VK_SHADER_STAGE_COMPUTE_BIT;
    constexpr VkShaderStageFlags drawStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    // Frame, source, target, state, order, buckets, births, cells, splat, grid, scene, the cells' stamps.
    std::vector<VkDescriptorSetLayoutBinding> pool;
    for (uint32_t i = 0; i < 9; ++i)
      pool.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                      i == 0 || i == 2 || i == 4 ? computeStage | drawStages : VkShaderStageFlags(computeStage),
                      nullptr});
    pool.push_back({9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, computeStage, nullptr});
    pool.push_back({10, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, computeStage, nullptr});
    pool.push_back({11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, computeStage, nullptr});
    setLayout(pool, poolLayout);
    setLayout({{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
               {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sprites, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}},
              drawLayout);
    // The grid, ReflectionTarget's images in order, then the state.
    std::vector<VkDescriptorSetLayoutBinding> reflected;
    for (uint32_t i = 0; i < 8; ++i)
      reflected.push_back({i, reflectImageType(i), 1, computeStage, nullptr});
    reflected.push_back({8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, computeStage, nullptr});
    setLayout(reflected, reflectLayout);
    pipelineLayout({poolLayout}, 0, computeLayout);
    pipelineLayout({poolLayout, drawLayout}, 0, drawPipelineLayout);
    pipelineLayout({reflectLayout}, sizeof(ReflectPush), reflectPipelineLayout);
    const VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                   .magFilter = VK_FILTER_LINEAR,
                                   .minFilter = VK_FILTER_LINEAR,
                                   .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                                   .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .maxLod = VK_LOD_CLAMP_NONE};
    check(pipeline::createSampler(device, &info, nullptr, &sampler));
  }

  VkShaderModule Systems::Gpu::module(uint32_t index, const uint32_t *words, size_t bytes) {
    if (!modules[index]) {
      const VkShaderModuleCreateInfo info{
          .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = words};
      check(pipeline::createShaderModule(device, &info, nullptr, &modules[index]));
    }
    return modules[index];
  }

  bool Systems::Gpu::prepareCompute(Stage stage) {
    if (compute[stage])
      return true;
    struct Code {
      const uint32_t *words;
      size_t bytes;
    };
    const Code codes[StageCount] = {
        {systemSimulateShader, sizeof(systemSimulateShader)}, {systemBirthShader, sizeof(systemBirthShader)},
        {systemFinishShader, sizeof(systemFinishShader)},     {systemPlaceShader, sizeof(systemPlaceShader)},
        {systemResolveShader, sizeof(systemResolveShader)},   {systemReflectShader, sizeof(systemReflectShader)}};
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                     .module = module(stage, codes[stage].words, codes[stage].bytes),
                                                     .pName = "main"},
                                           .layout = stage == Reflect ? reflectPipelineLayout : computeLayout};
    const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &compute[stage]);
    if (result != VK_SUCCESS && result != VK_NOT_READY)
      throw result;
    return compute[stage] != VK_NULL_HANDLE;
  }

  bool Systems::Gpu::preparePipelines(VkRenderPass target, bool reflections) {
    bool ready = true;
    for (const auto stage : {Simulate, Birth, Finish, Place})
      ready &= prepareCompute(stage);
    // (Compiled ahead; the particles do not wait for their reflections.)
    if (reflections)
      for (const auto stage : {Resolve, Reflect})
        prepareCompute(stage);
    if (target != pass && drawPipeline) {
      pipeline::destroyPipeline(device, drawPipeline, nullptr);
      drawPipeline = VK_NULL_HANDLE;
    }
    pass = target;
    if (!drawPipeline) {
      const auto result = createDrawPipeline(device, module(StageCount, systemVertShader, sizeof(systemVertShader)),
                                             module(StageCount + 1, systemFragShader, sizeof(systemFragShader)),
                                             drawPipelineLayout, pass, true, &drawPipeline);
      if (result != VK_SUCCESS && result != VK_NOT_READY)
        throw result;
    }
    return ready && drawPipeline;
  }

  void Systems::Gpu::ensurePool(uint32_t size) {
    if (!state) {
      state = buffer(physical, device, stateBytes,
                     storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                         VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      buckets = buffer(physical, device, bucketBytes, storage | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      splat = buffer(physical, device, splatBytes, storage | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      for (auto &s : slots) {
        s.frame = buffer(physical, device, frameBytes, storage, true);
        s.readback = buffer(physical, device, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 11},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6 + sprites},
                                              {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}};
        const VkDescriptorPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                              .maxSets = 3,
                                              .poolSizeCount = 4,
                                              .pPoolSizes = sizes};
        check(vkCreateDescriptorPool(device, &info, nullptr, &s.pool));
      }
    }
    if (size != capacity) {
      // (Settings change with the device idle or not: the old pool may be in
      // use, so a new size waits for it.)
      if (capacity)
        check(vkDeviceWaitIdle(device));
      for (auto &p : particles)
        p = buffer(physical, device, VkDeviceSize(size) * sizeof(scene::SystemParticle), storage);
      order = buffer(physical, device, VkDeviceSize(size) * 4, storage);
      capacity = size;
      empty = true;
    }
  }

  void Systems::Gpu::ensureGrid(VkCommandBuffer command) {
    if (!grid) {
      const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .imageType = VK_IMAGE_TYPE_3D,
                                   .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                   .extent = {gridAcross, gridUp, gridAcross},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
      check(vkCreateImage(device, &info, nullptr, &grid));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, grid, &requirements);
      const VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(device, &allocation, nullptr, &gridMemory));
      check(vkBindImageMemory(device, grid, gridMemory, 0));
      const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                       .image = grid,
                                       .viewType = VK_IMAGE_VIEW_TYPE_3D,
                                       .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                       .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(device, &view, nullptr, &gridView));
    }
    if (!gridReady) {
      const VkImageMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                         .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                         .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .image = grid,
                                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &barrier);
      gridReady = true;
    }
  }

  Systems::Systems(VkPhysicalDevice physical, VkDevice device) : m(std::make_unique<Gpu>()) {
    m->physical = physical;
    m->device = device;
    m->createLayouts();
  }
  Systems::~Systems() = default;

  void Systems::selectFrame(uint32_t slot) {
    auto &g = *m;
    g.slot = slot % gpuFrameCount;
    g.poolSet = VK_NULL_HANDLE;
    g.drawn = false;
    auto &s = g.slots[g.slot];
    if (s.pool)
      vkResetDescriptorPool(g.device, s.pool, 0);
    if (std::exchange(s.submitted, false)) {
      // The frame's own count, and what the pool had no room for (simulate).
      const auto *values = static_cast<const uint32_t *>(s.readback->mapped);
      m_live = values[0];
      m_dropped = values[1];
    }
  }

  bool Systems::simulate(VkCommandBuffer command, const scene::ParticleSystemFrame &frame, const SystemInputs &inputs,
                         const TextureLookup &texture, VkRenderPass target) {
    auto &g = *m;
    g.drawn = false;
    // (Reflections show what the last frame drew, or nothing.)
    g.gridFilled = false;
    if (!frame.enabled || !frame.live || !inputs.scene || !frame.capacity) {
      // Nothing lives: the pool starts over with the next birth.
      g.empty = true;
      m_live = 0;
      return false;
    }
    if (!g.preparePipelines(target, inputs.reflections))
      return false;
    gpu::GpuScope scope(command, "Particles: systems");
    g.ensurePool(frame.capacity);
    g.ensureGrid(command);
    auto &slot = g.slots[g.slot];
    const VkDeviceSize birthBytes = std::max<VkDeviceSize>(frame.births.size() * sizeof(scene::SystemParticle), 64);
    if (!slot.births || slot.births->bytes < birthBytes)
      slot.births = buffer(g.physical, g.device, birthBytes * 2, storage, true);
    std::memcpy(slot.births->mapped, frame.births.data(), frame.births.size() * sizeof(scene::SystemParticle));

    const uint32_t up = std::min(inputs.upAxis, 2u), written = g.parity;
    const bool grid = inputs.reflections && g.compute[Gpu::Resolve];
    GpuFrame f{};
    std::memcpy(f.viewProjection, inputs.viewProjection.data(), sizeof(f.viewProjection));
    const auto &v = inputs.view;
    const auto &p = inputs.viewProjection;
    // The view's depth axis, towards what the camera sees (clip w grows).
    const float w = std::sqrt(p[3] * p[3] + p[7] * p[7] + p[11] * p[11]);
    const float cell = gridCellMeters / std::max(inputs.metersPerUnit, 1e-6f);
    for (int i = 0; i < 3; ++i) {
      f.camera[i] = -(v[i * 4 + 0] * v[12] + v[i * 4 + 1] * v[13] + v[i * 4 + 2] * v[14]);
      f.right[i] = v[i * 4 + 0];
      f.up[i] = v[i * 4 + 1];
      f.forward[i] = p[i * 4 + 3] / std::max(w, 1e-20f);
      f.ambient[i] = inputs.ambient[i];
      f.cellEye[i] = inputs.cellEye[i];
      // A quarter of the grid lies below the camera, the rest above it.
      const uint32_t below = uint32_t(i) == up ? gridUp / 4 : gridAcross / 2;
      f.grid[i] = (std::floor(f.camera[i] / cell) - float(below)) * cell;
    }
    g.clock += frame.seconds;
    f.camera[3] = float(g.clock);
    f.forward[3] = inputs.exposure;
    f.worldUp[up] = 1;
    // A particle's light follows the place it is in over a seventh of a second.
    f.worldUp[3] = 1 - std::exp(-frame.seconds * 7);
    f.ambient[3] = inputs.lightScale;
    const bool cells = inputs.cells && inputs.cellUnits > 0 && inputs.cellsPerSide > 1;
    f.cellEye[3] = cells ? inputs.cellUnits : 0;
    f.cells[0] = inputs.cellsPerSide;
    f.cells[1] = inputs.cellLevels;
    f.cells[2] = cells ? inputs.cellStamps : 0;
    f.cells[3] = inputs.cellStamp;
    // View depth from the device depth, as raster.vert's sprites.
    if (w > 1e-10f) {
      const float a = (p[2] * p[3] + p[6] * p[7] + p[10] * p[11]) / (w * w);
      f.depthScale[0] = a;
      f.depthScale[1] = p[14] - a * p[15];
      f.depthScale[2] = 1;
    }
    f.depthScale[3] = inputs.glowLevel;
    f.counts[0] = uint32_t(frame.births.size());
    f.counts[1] = g.capacity;
    f.counts[2] = written;
    f.counts[3] = grid;
    std::copy_n(inputs.display, 3, f.display);
    f.grid[3] = cell;
    std::memcpy(slot.frame->mapped, &f, sizeof(f));
    // The systems, each with its place among the frame's distinct textures.
    auto *systems = reinterpret_cast<scene::ParticleSystem *>(static_cast<char *>(slot.frame->mapped) + sizeof(f));
    g.textures.clear();
    for (size_t i = 0; i < frame.systems.size(); ++i) {
      auto system = frame.systems[i];
      if (const auto &material = frame.materials[i]) {
        const auto [image, srgb] = texture(material, command);
        auto known = std::find_if(g.textures.begin(), g.textures.end(),
                                  [view = image.imageView](const auto &other) { return other.imageView == view; });
        if (known == g.textures.end() && g.textures.size() < sprites)
          known = g.textures.insert(known, image);
        // (Past the last place: drawn with the first texture.)
        system.flags[1] = known == g.textures.end() ? 0 : uint32_t(known - g.textures.begin());
        if (srgb)
          system.flags[2] |= scene::ParticleSystem::linearColors;
      }
      std::memcpy(&systems[i], &system, sizeof(system));
    }
    if (g.textures.empty())
      return false;

    const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = slot.pool,
                                               .descriptorSetCount = 1,
                                               .pSetLayouts = &g.poolLayout};
    check(vkAllocateDescriptorSets(g.device, &allocate, &g.poolSet));
    const VkBuffer buffers[9] = {slot.frame->handle,
                                 g.particles[written ^ 1u]->handle,
                                 g.particles[written]->handle,
                                 g.state->handle,
                                 g.order->handle,
                                 g.buckets->handle,
                                 slot.births->handle,
                                 cells ? inputs.cells : g.state->handle,
                                 g.splat->handle};
    VkDescriptorBufferInfo ranges[9];
    VkWriteDescriptorSet writes[12];
    for (uint32_t i = 0; i < 9; ++i) {
      ranges[i] = {buffers[i], 0, VK_WHOLE_SIZE};
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = g.poolSet,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                   .pBufferInfo = &ranges[i]};
    }
    const VkDescriptorImageInfo gridImage{VK_NULL_HANDLE, g.gridView, VK_IMAGE_LAYOUT_GENERAL};
    writes[9] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 .dstSet = g.poolSet,
                 .dstBinding = 9,
                 .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 .pImageInfo = &gridImage};
    const VkWriteDescriptorSetAccelerationStructureKHR accel{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &inputs.scene};
    writes[10] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .pNext = &accel,
                  .dstSet = g.poolSet,
                  .dstBinding = 10,
                  .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
    writes[11] = writes[7]; // the cells' buffer
    writes[11].dstBinding = 11;
    vkUpdateDescriptorSets(g.device, 12, writes, 0, nullptr);

    // Last frame's reads and writes, then this frame's clears.
    constexpr VkPipelineStageFlags readers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                                             VK_PIPELINE_STAGE_TRANSFER_BIT;
    memoryBarrier(command, readers, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT);
    if (std::exchange(g.empty, false))
      vkCmdFillBuffer(command, g.state->handle, 0, VK_WHOLE_SIZE, 0);
    else {
      vkCmdFillBuffer(command, g.state->handle, written * 4, 4, 0);
      vkCmdFillBuffer(command, g.state->handle, 8, 4, 0); // dropped
    }
    vkCmdFillBuffer(command, g.buckets->handle, 0, VK_WHOLE_SIZE, 0);
    if (grid) {
      vkCmdFillBuffer(command, g.splat->handle, 0, VK_WHOLE_SIZE, 0);
      vkCmdFillBuffer(command, g.state->handle, boundsOffset, 16, ~0u);
      vkCmdFillBuffer(command, g.state->handle, boundsOffset + 16, 16, 0);
    }
    memoryBarrier(command,
                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                      VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                      VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.computeLayout, 0, 1, &g.poolSet, 0, nullptr);
    const auto bind = [&](Gpu::Stage stage) {
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.compute[stage]);
    };
    {
      gpu::GpuScope move(command, "Particles: move and light");
      // (The indirect sizes are last frame's: as many as it kept.)
      bind(Gpu::Simulate);
      vkCmdDispatchIndirect(command, g.state->handle, dispatchOffset);
      if (!frame.births.empty()) {
        bind(Gpu::Birth);
        vkCmdDispatch(command, uint32_t((frame.births.size() + 63) / 64), 1, 1);
      }
    }
    memoryBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    {
      gpu::GpuScope sort(command, "Particles: sort and fill the reflection grid");
      bind(Gpu::Finish);
      vkCmdDispatch(command, 1, 1, 1);
      memoryBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
      bind(Gpu::Place);
      vkCmdDispatchIndirect(command, g.state->handle, dispatchOffset);
      if (grid) {
        computeBarrier(command);
        bind(Gpu::Resolve);
        vkCmdDispatch(command, gridAcross / 4, gridUp / 4, gridAcross / 4);
        std::copy_n(f.grid, 4, g.gridOrigin);
        g.gridExposure = inputs.exposure;
        g.gridUpAxis = up;
      }
      g.gridFilled = grid;
    }
    memoryBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, readers,
                  VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy copies[] = {{written * 4, 0, 4}, {8, 4, 4}};
    vkCmdCopyBuffer(command, g.state->handle, slot.readback->handle, 2, copies);
    slot.submitted = true;
    g.parity ^= 1u;
    g.drawn = true;
    return true;
  }

  void Systems::draw(VkCommandBuffer command, VkExtent2D extent, VkDescriptorImageInfo sceneDepth) {
    auto &g = *m;
    if (!g.drawn || !g.poolSet)
      return;
    gpu::GpuScope scope(command, "Particles: draw systems", extent);
    auto &slot = g.slots[g.slot];
    const bool depth = sceneDepth.imageView != VK_NULL_HANDLE;
    auto *frame = static_cast<GpuFrame *>(slot.frame->mapped);
    if (!depth)
      frame->depthScale[2] = 0; // hard edges
    frame->right[3] = float(extent.width);
    frame->up[3] = float(extent.height);
    VkDescriptorSet set;
    const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = slot.pool,
                                               .descriptorSetCount = 1,
                                               .pSetLayouts = &g.drawLayout};
    if (vkAllocateDescriptorSets(g.device, &allocate, &set) != VK_SUCCESS)
      return;
    g.textures.resize(sprites, g.textures.front());
    const VkDescriptorImageInfo depthImage =
        depth ? VkDescriptorImageInfo{g.sampler, sceneDepth.imageView, sceneDepth.imageLayout} : g.textures.front();
    const VkWriteDescriptorSet writes[] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = 0,
                                            .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            .pImageInfo = &depthImage},
                                           {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            .dstSet = set,
                                            .dstBinding = 1,
                                            .descriptorCount = sprites,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            .pImageInfo = g.textures.data()}};
    vkUpdateDescriptorSets(g.device, 2, writes, 0, nullptr);
    const VkViewport viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.drawPipeline);
    const VkDescriptorSet sets[] = {g.poolSet, set};
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.drawPipelineLayout, 0, 2, sets, 0, nullptr);
    vkCmdDrawIndirect(command, g.state->handle, drawOffset, 1, sizeof(VkDrawIndirectCommand));
  }

  bool Systems::reflect(VkCommandBuffer command, const ReflectionTarget &target) {
    auto &g = *m;
    auto &slot = g.slots[g.slot];
    if (!g.gridFilled || !slot.pool || !g.compute[Gpu::Reflect])
      return false;
    gpu::GpuScope scope(command, "Particles: reflections", target.extent);
    VkDescriptorSet set;
    const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = slot.pool,
                                               .descriptorSetCount = 1,
                                               .pSetLayouts = &g.reflectLayout};
    check(vkAllocateDescriptorSets(g.device, &allocate, &set));
    const VkImageView views[] = {g.gridView,    target.target,      target.diffuse, target.specular,
                                 target.normal, target.hitDistance, target.depth,   target.mirrors};
    VkDescriptorImageInfo images[8];
    VkWriteDescriptorSet writes[9];
    for (uint32_t i = 0; i < 8; ++i) {
      const auto type = reflectImageType(i);
      images[i] = {type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_NULL_HANDLE : g.sampler, views[i],
                   VK_IMAGE_LAYOUT_GENERAL};
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = set,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType = type,
                   .pImageInfo = &images[i]};
    }
    const VkDescriptorBufferInfo state{g.state->handle, 0, VK_WHOLE_SIZE};
    writes[8] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 .dstSet = set,
                 .dstBinding = 8,
                 .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 .pBufferInfo = &state};
    vkUpdateDescriptorSets(g.device, 9, writes, 0, nullptr);
    ReflectPush push{};
    std::memcpy(push.inverseCamera, target.inverseCameraRelative.data(), sizeof(push.inverseCamera));
    std::copy_n(target.eye, 3, push.eye);
    push.eye[3] = 1 / std::max(g.gridExposure, 1e-20f);
    for (int i = 0; i < 3; ++i)
      push.forward[i] = target.view[i * 4 + 2];
    push.forward[3] = target.mirrored ? 1.f : 0.f;
    std::copy_n(g.gridOrigin, 4, push.grid);
    std::copy_n(target.jitter, 2, push.jitter);
    push.jitter[2] = float(g.gridUpAxis);
    push.jitter[3] = target.reconstruction ? -1.f : target.hitDistanceScale;
    // The grid (last frame's) and the images the opaque pass wrote.
    computeBarrier(command);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.compute[Gpu::Reflect]);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, g.reflectPipelineLayout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(command, g.reflectPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (target.extent.width + 7) / 8, (target.extent.height + 7) / 8, 1);
    computeBarrier(command);
    return true;
  }
} // namespace remix::particles
