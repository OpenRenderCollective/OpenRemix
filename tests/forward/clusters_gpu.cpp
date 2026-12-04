#include "forward/bindings.h"
#include "forward/mixed/map.h"
#include "forward/shaders/embedded.h"
#include "cluster_shaders/embedded.h"
#include "gpu_fixture.h"
#include <algorithm>
#include <cmath>
#include <exception>

using namespace remix;
using namespace remix::forward;
using namespace remix::forward::test;
namespace {
  using UInt4 = std::array<uint32_t, 4>;
  constexpr uint32_t maximumCells = 128;
  struct Gpu {
    VkDevice device;
    Buffer frame, lights, clusters, results;
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkPipeline build{}, query{};
    VkDescriptorPool pool{};
    VkSampler sampler{};
    ~Gpu() {
      if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
      if (sampler) vkDestroySampler(device, sampler, nullptr);
      if (build) vkDestroyPipeline(device, build, nullptr);
      if (query) vkDestroyPipeline(device, query, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    }
  };
  VkPipeline pipeline(Gpu &gpu, const uint32_t *code, size_t bytes) {
    const VkShaderModuleCreateInfo moduleInfo{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes, .pCode = code};
    VkShaderModule module{};
    check(vkCreateShaderModule(gpu.device, &moduleInfo, nullptr, &module));
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
        .layout = gpu.layout};
    VkPipeline result{};
    const auto status = vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
    vkDestroyShaderModule(gpu.device, module, nullptr);
    check(status);
    return result;
  }
}
int main() try {
  Fixture fixture(false);
  Gpu gpu{fixture.device};
  mixed::OcclusionMap occlusion(fixture.physical, gpu.device, {1, 1}, VK_FORMAT_R32_UINT, 1);
  Buffer staging;
  staging.create(fixture.physical, gpu.device, sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  const uint32_t zero = 0;
  staging.write(&zero, sizeof(zero));
  fixture.begin();
  occlusion.upload(fixture.command, staging.handle, 0);
  fixture.finish();
  const VkSamplerCreateInfo samplerInfo{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  check(vkCreateSampler(gpu.device, &samplerInfo, nullptr, &gpu.sampler));
  const VkDescriptorSetLayoutBinding bindings[] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
  const VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = uint32_t(std::size(bindings)), .pBindings = bindings};
  check(vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &gpu.setLayout));
  const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &gpu.setLayout};
  check(vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &gpu.layout));
  gpu.build = pipeline(gpu, clusterShader, sizeof(clusterShader));
  gpu.query = pipeline(gpu, cluster_input::queryShader, sizeof(cluster_input::queryShader));
  gpu.frame.create(fixture.physical, gpu.device, sizeof(FrameData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  gpu.lights.create(fixture.physical, gpu.device, 513 * sizeof(LightData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  constexpr uint32_t clusterWords = maximumCells * (64 + clusterHeaderWords);
  gpu.clusters.create(fixture.physical, gpu.device, clusterWords * sizeof(uint32_t),
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  gpu.results.create(fixture.physical, gpu.device, maximumCells * 2 * sizeof(UInt4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}};
  const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = uint32_t(std::size(sizes)), .pPoolSizes = sizes};
  check(vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &gpu.pool));
  const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = gpu.pool, .descriptorSetCount = 1, .pSetLayouts = &gpu.setLayout};
  VkDescriptorSet set{};
  check(vkAllocateDescriptorSets(gpu.device, &allocate, &set));
  const VkDescriptorBufferInfo buffers[] = {gpu.frame.descriptor(), gpu.lights.descriptor(),
                                           gpu.clusters.descriptor(), gpu.results.descriptor()};
  VkWriteDescriptorSet writes[4];
  for (uint32_t i = 0; i < 4; ++i)
    writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = bindings[i].binding, .descriptorCount = 1, .descriptorType = bindings[i].descriptorType,
        .pBufferInfo = &buffers[i]};
  vkUpdateDescriptorSets(gpu.device, 4, writes, 0, nullptr);
  auto occlusionImage = occlusion.descriptor();
  occlusionImage.sampler = gpu.sampler;
  const VkWriteDescriptorSet occlusionWrite{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
      .dstBinding = 9, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &occlusionImage};
  vkUpdateDescriptorSets(gpu.device, 1, &occlusionWrite, 0, nullptr);
  uint32_t cases = 0;
  auto run = [&](std::span<const LightData> lights, uint32_t prefix, uint32_t capacity,
                 bool clustered, float sign, uint32_t columns = 2, bool membership = false) {
    FrameData frame{};
    frame.view = frame.inverseProjection = scene::identity();
    frame.view[10] = sign;
    const uint32_t cells = columns * 4;
    frame.grid = {columns, 2, 2, cells};
    frame.depth = {.1f, 10, 0, sign};
    frame.target[2] = uint32_t(lights.size());
    frame.clusterInfo = {capacity, prefix == UINT32_MAX ? 0 : prefix + 1, 0, 0};
    if (membership) frame.occlusion[2] = 0x80000000u;
    if (clustered) frame.clusterInfo[1] |= clusteredBakedTail;
    gpu.frame.write(&frame, sizeof(frame));
    auto prepared = std::vector<LightData>(lights.begin(), lights.end());
    const float radiusScale = viewRadiusScale(frame.view);
    for (auto &light : prepared)
      light.clusterBounds = clusterSphereBounds(frame.view,
          {light.positionRadius[0], light.positionRadius[1], light.positionRadius[2]}, light.shaping[2], radiusScale);
    gpu.lights.write(prepared.data(), prepared.size() * sizeof(LightData));
    std::vector<uint32_t> cleared(clusterWords, 0xdeadbeefu);
    gpu.clusters.write(cleared.data(), cleared.size() * sizeof(uint32_t));
    fixture.begin();
    vkCmdBindDescriptorSets(fixture.command, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &set, 0, nullptr);
    vkCmdBindPipeline(fixture.command, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.build);
    vkCmdDispatch(fixture.command, (cells + 63) / 64 + 1, 1, 1);
    VkMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(fixture.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    vkCmdBindPipeline(fixture.command, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.query);
    vkCmdDispatch(fixture.command, (cells * 2 + 63) / 64, 1, 1);
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(fixture.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    fixture.finish();
    std::array<UInt4, maximumCells * 2> results;
    gpu.results.read(results.data(), sizeof(results));
    gpu.clusters.read(cleared.data(), cleared.size() * sizeof(uint32_t));
    const uint32_t runtime = prefix == UINT32_MAX ? uint32_t(lights.size()) : prefix;
    for (uint32_t cell = 0; cell < cells; ++cell) {
      const float depthMinimum = cell < columns * 2 ? .1f : 1.f, depthMaximum = cell < columns * 2 ? 1.f : 10.f;
      const Vec3 low{float(cell % columns) / columns * 2 - 1, (cell / columns) % 2 ? 0.f : -1.f,
                     sign > 0 ? depthMinimum : -depthMaximum};
      const Vec3 high{float(cell % columns + 1) / columns * 2 - 1, (cell / columns) % 2 ? 1.f : 0.f,
                      sign > 0 ? depthMaximum : -depthMinimum};
      std::vector<uint32_t> all, active;
      for (uint32_t i = 0; i < lights.size(); ++i) {
        float distance2 = 0;
        for (uint32_t c = 0; c < 3; ++c) {
          const float centre = lights[i].positionRadius[c] * (c == 2 ? sign : 1);
          const float delta = centre - std::clamp(centre, low[c], high[c]);
          distance2 += delta * delta;
        }
        if (distance2 <= lights[i].shaping[2] * lights[i].shaping[2]) {
          all.push_back(i);
          if (i < runtime) active.push_back(i);
        }
      }
      for (uint32_t receiver = 0; receiver < 2; ++receiver) {
        const bool fallback = receiver == 1 && prefix != UINT32_MAX;
        const auto &selected = fallback ? all : active;
        const bool linear = (fallback && !clustered) || selected.size() > capacity;
        const uint32_t count = linear ? (fallback ? uint32_t(lights.size()) : runtime) : uint32_t(selected.size());
        UInt4 expected{count, uint32_t(linear), count == 0 ? UINT32_MAX : linear ? 0u : selected.front(),
                             count == 0 ? UINT32_MAX : linear ? count - 1 : selected.back()};
        require(results[cell * 2 + receiver] == expected,
                "Cluster GPU query preserves complete covered/uncovered light selection and overflow");
        if (!linear)
          for (uint32_t i = 0; i < count; ++i)
            require(cleared[cell * (capacity + clusterHeaderWords) + clusterHeaderWords + i] == selected[i],
                    "Stored cluster indices retain sorted late lights and runtime prefix ownership");
      }
      if (membership) {
        uint32_t expectedMembership = 0;
        for (const auto index : active) expectedMembership |= 1u << index;
        require(cleared[cell * (capacity + clusterHeaderWords)] == expectedMembership,
                "Membership header retains each runtime hit, including overflow and bit 31");
      }
    }
    if (clustered ? lights.empty() : runtime == 0) {
      const uint32_t stride = capacity + clusterHeaderWords;
      for (uint32_t cell = 0; cell < cells; ++cell) {
        const uint32_t base = cell * stride;
        require(cleared[base] == 0 && cleared[base + 1] == 0, "Empty clusters clear both count headers");
        for (uint32_t i = clusterHeaderWords; i < stride; ++i)
          require(cleared[base + i] == 0xdeadbeefu, "Empty clusters leave unused indices untouched");
      }
    }
    ++cases;
  };
  run({}, UINT32_MAX, 1, false, 1, 17); // Empty final partial workgroup.
  std::vector<LightData> lights(70);
  for (auto &light : lights) { light.positionRadius = {-.5f, -.5f, .5f, .1f}; light.shaping[2] = .1f; }
  for (float sign : {1.f, -1.f})
    for (uint32_t capacity : {1u, 2u, 64u})
      for (bool clustered : {false, true}) {
        run({}, 0, capacity, clustered, sign);
        run(std::span(lights).first(1), 0, capacity, clustered, sign);
        run(lights, 1, capacity, clustered, sign);
        run(lights, 65, capacity, clustered, sign);
        run(lights, UINT32_MAX, capacity, clustered, sign);
      }
  for (uint32_t i = 0; i < lights.size() - 1; ++i) lights[i].positionRadius[0] = 100;
  run(lights, 1, 64, true, 1);
  // Membership must retain near/far tangencies, both view-depth signs,
  // prefix ownership and overflow even when every sphere shares one depth.
  for (float depth : {-.5f, 0.f, .1f, .5f, 1.f, 1.5f, 10.f, 10.5f, 100.f})
    for (float radius : {0.f, .5f, 1.f, 100.f}) {
      for (auto &light : lights) {
        light.positionRadius = {-.5f, -.5f, depth, radius};
        light.shaping[2] = radius;
      }
      for (float sign : {1.f, -1.f})
        for (bool clustered : {false, true})
          run(lights, 1, 2, clustered, sign);
    }
  // Shared batches cross light boundaries independently of cell workgroups.
  // Include full, partial and entirely inactive dispatched workgroups.
  lights.resize(128);
  for (auto &light : lights) {
    light.positionRadius = {0, 0, .5f, 100};
    light.shaping[2] = 100;
  }
  for (uint32_t size : {63u, 64u, 65u, 127u, 128u})
    for (uint32_t columns : {2u, 16u, 17u})
      for (bool clustered : {false, true})
        run(std::span(lights).first(size), 1, 64, clustered, 1, columns);
  for (auto &light : lights) light.positionRadius[0] = 1000;
  for (uint32_t size : {63u, 64u, 65u, 127u, 128u}) {
    lights[size - 1].positionRadius[0] = 0;
    for (uint32_t columns : {2u, 16u, 17u})
      for (bool clustered : {false, true})
        run(std::span(lights).first(size), 1, 64, clustered, 1, columns);
    lights[size - 1].positionRadius[0] = 1000;
  }
  // Check the broad phase with one late hit, both sides of the gate, and a
  // workgroup containing cells from different depth slices.
  lights.resize(513, lights.front());
  for (uint32_t size : {511u, 512u, 513u}) {
    lights[size - 1].positionRadius[0] = 0;
    run(std::span(lights).first(size), 1, 64, true, 1, 17);
    run(std::span(lights).first(size), 1, 64, true, -1, 17);
    lights[size - 1].positionRadius[0] = 1000;
  }
  for (auto &light : lights) light.positionRadius[0] = 0;
  run(lights, 1, 64, true, 1, 17);
  lights.assign(33, {});
  for (uint32_t i = 0; i < lights.size(); ++i) {
    auto &light = lights[i];
    light.positionRadius = {3, 0, 3, .1f};
    light.shaping[2] = 100;
  }
  run(lights, 32, 64, true, 1, 2, true);
  run(lights, 32, 2, true, 1, 2, true);
  require(validationErrors.load() == 0, "Cluster dispatch and receiver queries remain validation-clean");
  std::printf("Clustered baked-tail GPU membership and independent overflow passed (%u cases)\n", cases);
  return 0;
} catch (VkResult result) {
  std::fprintf(stderr, "Cluster GPU test failed with Vulkan status %d\n", int(result));
  return 1;
} catch (const std::exception &error) {
  std::fprintf(stderr, "Cluster GPU test failed: %s\n", error.what());
  return 1;
}
