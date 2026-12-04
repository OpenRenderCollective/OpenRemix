#include "forward/depth_batch/batch.h"
#include "forward/draw_uploads.h"
#include "forward/lighting.h"
#include "forward/options.h"
#include "forward/opaque_batch/arena.h"
#include "forward/shaders/embedded.h"
#include "gpu_fixture.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <utility>
#include <vector>

using namespace remix::forward;
using namespace remix::forward::test;
namespace {
  void verifyDrawUploadRanges() {
    using Range = std::pair<size_t, size_t>;
    const std::array<DrawUploadStamp, 5> initial{
        DrawUploadStamp{.version = 3}, DrawUploadStamp{.version = 3, .surface = 1},
        DrawUploadStamp{.empty = true}, DrawUploadStamp{}, DrawUploadStamp{.version = 4}};
    auto ranges = [](size_t count, std::span<const DrawUploadStamp> current,
                     std::span<const DrawUploadStamp> previous) {
      std::vector<Range> result;
      forEachDrawUpload(count, current, previous, [&](size_t first, size_t length) {
        result.emplace_back(first, length);
      });
      return result;
    };
    require(ranges(6, initial, {}) == std::vector<Range>{{0, 6}}, "A fresh buffer uploads every row");
    require(ranges(6, initial, initial) == std::vector<Range>{{3, 1}, {5, 1}},
            "Only dynamic and untracked rows upload for a settled frame");
    auto changed = initial;
    changed[1].materialFlags = 16;
    changed[2] = {.version = 9};
    require(ranges(6, changed, initial) == std::vector<Range>{{1, 3}, {5, 1}},
            "Changed lighting, newly visible and dynamic rows share a copy");
    std::swap(changed[0], changed[4]);
    require(ranges(5, changed, initial) == std::vector<Range>{{0, 5}}, "Reordered rows cannot reuse old offsets");
    require(ranges(5, initial, std::span(initial).first(2)) == std::vector<Range>{{2, 3}},
            "Growth after a shorter frame refreshes the newly addressable rows");
  }

  // Both command generators have three storage descriptors and a small
  // push block. Read the output only after dispatch and queue retirement.
  struct IndirectCompute {
    Fixture &fixture;
    VkDescriptorSetLayout setLayout;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline pipeline;

    IndirectCompute(Fixture &f, uint32_t firstBinding, std::span<const VkDescriptorBufferInfo, 3> buffers,
                    std::span<const uint32_t> code, uint32_t pushSize) : fixture(f) {
      std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
      for (uint32_t i = 0; i < bindings.size(); ++i)
        bindings[i] = {firstBinding + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      const VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
      check(vkCreateDescriptorSetLayout(f.device, &setInfo, nullptr, &setLayout));
      const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
      const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
          .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
      check(vkCreateDescriptorPool(f.device, &poolInfo, nullptr, &pool));
      const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
          .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
      check(vkAllocateDescriptorSets(f.device, &allocation, &set));
      std::array<VkWriteDescriptorSet, 3> writes{};
      for (uint32_t i = 0; i < writes.size(); ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = firstBinding + i,
                     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[i]};
      vkUpdateDescriptorSets(f.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
      const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushSize};
      const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
          .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
      check(vkCreatePipelineLayout(f.device, &layoutInfo, nullptr, &layout));
      const VkShaderModuleCreateInfo shaderInfo{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
          .codeSize = code.size_bytes(), .pCode = code.data()};
      VkShaderModule shader;
      check(vkCreateShaderModule(f.device, &shaderInfo, nullptr, &shader));
      const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"}, .layout = layout};
      const auto status = vkCreateComputePipelines(f.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
      vkDestroyShaderModule(f.device, shader, nullptr);
      check(status);
    }

    ~IndirectCompute() {
      vkDestroyPipeline(fixture.device, pipeline, nullptr);
      vkDestroyPipelineLayout(fixture.device, layout, nullptr);
      vkDestroyDescriptorPool(fixture.device, pool, nullptr);
      vkDestroyDescriptorSetLayout(fixture.device, setLayout, nullptr);
    }

    template <typename Settings> void dispatch(const Settings &settings, uint32_t groups) {
      fixture.begin();
      vkCmdBindPipeline(fixture.command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(fixture.command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdPushConstants(fixture.command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(settings), &settings);
      vkCmdDispatch(fixture.command, groups, 1, 1);
      const VkMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
          .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(fixture.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &barrier, 0, nullptr, 0, nullptr);
      fixture.finish();
    }
  };

  void verifyOpaqueEmission(Fixture &fixture) {
    struct BoundsRow { Vec3 minimum; uint32_t first; Vec3 maximum; uint32_t count; };
    struct Settings { Matrix camera; VkExtent2D extent; uint32_t bounds, firstTemplate; };
    const BoundsRow boxes[] = {
        {{-.1f, -.1f, .1f}, 0, {.1f, .1f, .2f}, 1},
        {{-.1f, -.1f, .7f}, 1, {.1f, .1f, .8f}, 2},
        {{1, 1, 1}, 3, {-1, -1, -1}, 1}};
    const VkDrawIndexedIndirectCommand templates[] = {
        {3, 1, 0, 4, 1}, {6, 1, 3, -2, 2}, {9, 1, 9, 9, 0}, {3, 1, 18, 5, 3}};
    VkDrawIndexedIndirectCommand actual[8]{};
    constexpr uint32_t storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    Buffer tile, bounds, commands;
    tile.create(fixture.physical, fixture.device, sizeof(Vec4), storage);
    bounds.create(fixture.physical, fixture.device, sizeof(boxes), storage);
    commands.create(fixture.physical, fixture.device, sizeof(actual), storage, Buffer::Memory::Readback);
    bounds.write(boxes, sizeof(boxes));
    commands.write(templates, sizeof(templates), sizeof(templates));
    const VkDescriptorBufferInfo buffers[] = {tile.descriptor(), bounds.descriptor(), commands.descriptor()};
    IndirectCompute emit(fixture, 1, buffers, opaqueEmitShader, sizeof(Settings));
    const Settings settings{remix::scene::identity(), {32, 32}, 3, 4};
    for (const float depth : {.4f, 1.f}) {
      const Vec4 reduced{depth, 0, 0, 0};
      tile.write(&reduced, sizeof(reduced));
      emit.dispatch(settings, 1);
      commands.read(actual, sizeof(actual));
      require(std::memcmp(actual + 4, templates, sizeof(templates)) == 0, "GPU emission preserves the templates");
      for (size_t i = 0; i < std::size(templates); ++i) {
        auto expected = templates[i];
        if (depth == .4f && (i == 1 || i == 2)) expected.indexCount = 0;
        require(std::memcmp(&actual[i], &expected, sizeof(expected)) == 0,
                "GPU emission recreates ordered commands and preserves unbounded draws");
      }
    }
  }

  void verifyFrustumCommands(Fixture &fixture) {
    struct Range {
      Vec3 minimum;
      uint32_t first;
      Vec3 maximum;
      uint32_t count;
    };
    constexpr uint32_t count = 137, lanes = 64;
    std::array<Range, count> ranges{};
    std::array<uint32_t, count> masks{};
    for (uint32_t i = 0; i < count; ++i) {
      const float x = i >= 60 && i <= 67 ? 0.f : float(int(i % 11) - 5) * .5f;
      ranges[i] = {{x - .125f, -.25f, .2f}, i * 3, {x + .125f, .25f, .7f}, 3};
      masks[i] = (i >= 60 && i <= 67) || i % 5 >= 2 ? 2 : i % 5;
    }
    Buffer input, eligibility, output;
    input.create(fixture.physical, fixture.device, sizeof(ranges), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    eligibility.create(fixture.physical, fixture.device, sizeof(masks), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    std::array<VkDrawIndexedIndirectCommand, count> actual{};
    output.create(fixture.physical, fixture.device, sizeof(actual), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                  Buffer::Memory::Readback);
    input.write(ranges.data(), sizeof(ranges));
    eligibility.write(masks.data(), sizeof(masks));
    struct Settings { std::array<Vec4, 6> planes; uint32_t count; };
    const VkDescriptorBufferInfo buffers[] = {input.descriptor(), eligibility.descriptor(), output.descriptor()};
    IndirectCompute compute(fixture, 0, buffers, depthBatchIndirectShader, sizeof(Settings));

    for (const float offset : {0.f, -.5f}) {
      auto camera = remix::scene::identity();
      camera[12] = offset;
      const ClipFrustum frustum(camera);
      const Settings settings{frustum.coefficients(), count};
      compute.dispatch(settings, (count + lanes - 1) / lanes);
      output.read(actual.data(), sizeof(actual));
      std::array<bool, count> visible{};
      for (uint32_t i = 0; i < count; ++i)
        visible[i] = masks[i] == 1 || (masks[i] == 2 && frustum.intersects({ranges[i].minimum, ranges[i].maximum, true}));
      for (uint32_t i = 0; i < count; ++i) {
        const bool first = visible[i] && (i % lanes == 0 || !visible[i - 1]);
        uint32_t end = i;
        if (first) {
          const uint32_t limit = std::min(count, i + lanes - i % lanes);
          while (end < limit && visible[end]) ++end;
        }
        require(actual[i].indexCount == (end - i) * 3 && actual[i].firstIndex == (first ? i * 3 : 0) &&
                    actual[i].instanceCount == 1 && actual[i].firstInstance == 0 && actual[i].vertexOffset == 0,
                "GPU frustum and ordered runs match the CPU reference");
      }
    }
  }

  struct Mesh {
    Buffer vertices, indices;
    std::vector<std::array<float, 4>> positions;
    explicit Mesh(Fixture &fixture, uint32_t stride, std::span<const uint32_t> input) {
      std::vector<std::byte> packed(5 * stride, std::byte{0x7f});
      for (uint32_t i = 0; i < 5; ++i) {
        positions.push_back({float(i), i == 2 ? -0.f : float(i) * .25f, float(i) * -.5f, 0});
        std::memcpy(packed.data() + i * stride, positions.back().data(), 12);
      }
      vertices.create(fixture.physical, fixture.device, packed.size(), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      indices.create(fixture.physical, fixture.device, input.size_bytes(), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
      vertices.write(packed.data(), packed.size());
      indices.write(input.data(), input.size_bytes());
    }
  };
}
int main() try {
  verifyDrawUploadRanges();
  Options defaults, ordinary;
  ordinary.staticDepthBatch = false;
  require(defaults.staticDepthBatch && !defaults.sameTargets(ordinary),
          "Disabling default batching recreates the matching pipeline targets");
  ordinary = defaults;
  ordinary.opaqueOcclusionCulling = false;
  require(defaults.opaqueOcclusionCulling && !defaults.sameTargets(ordinary),
          "Changing opaque culling recreates the depth-prepass targets");
  Fixture fixture(false, true);
  verifyFrustumCommands(fixture);
  verifyOpaqueEmission(fixture);
  const uint32_t aIndices[]{99, 0, 2, 1, 2, 3, 1, 99}, bIndices[]{2, 1, 0};
  auto a = std::make_shared<Mesh>(fixture, 48, aIndices);
  auto b = std::make_shared<Mesh>(fixture, 112, bIndices);
  {
    const opaque_batch::Source packedSources[]{
        {&a->vertices, &a->indices, 1, 3, 1, a},
        {&a->vertices, &a->indices, 4, 3, -1, a}};
    const auto arena = opaque_batch::Arena::build(fixture.physical, fixture.device, 48, packedSources);
    const uint32_t expected[]{0, 2, 1, 1, 2, 0};
    require(arena && arena->matches(packedSources) && arena->range(0).firstIndex == 0 &&
                arena->range(0).vertexOffset == 0 && arena->range(1).firstIndex == 3 &&
                arena->range(1).vertexOffset == 3 &&
                std::memcmp(arena->indices().mapped, expected, sizeof(expected)) == 0,
            "Color arena preserves range order, winding and signed base vertices");
    const auto *vertices = static_cast<const std::byte *>(arena->vertices().mapped);
    require(std::memcmp(vertices, a->positions[1].data(), 12) == 0 &&
                std::memcmp(vertices + 3 * 48, a->positions[0].data(), 12) == 0,
            "Each color range retains its original full vertex layout");
  }
  std::array<depth_batch::Source, 2> sources{{
      {&a->vertices, &a->indices, 48, 1, 6, 1, 11, true, a},
      {&b->vertices, &b->indices, 112, 0, 3, 0, 25, false, b}}};
  depth_batch::Batch batch(fixture.physical, fixture.device);
  depth_batch::Batch::GeometryCache cache;
  require(batch.prepare(sources, cache) && batch.indexCount() == 6 && batch.visibleSources() == 1,
          "Invisible source indices are excluded without discarding cached geometry");
  const auto positions = static_cast<const depth_batch::Position *>(batch.positions().mapped);
  for (uint32_t i = 0; i < 4; ++i)
    require(std::memcmp(positions[i].data(), a->positions[i + 1].data(), 12) == 0,
            "Batch preserves native local position bits, stride and signed base vertex");
  const uint32_t expectedA[]{0, 2, 1, 2, 3, 1};
  require(std::memcmp(batch.indices().mapped, expectedA, sizeof(expectedA)) == 0,
          "Batch preserves primitive order and vertex reuse");
  const VkBuffer originalPositions = batch.positions().handle;
  sources[0].visible = false;
  sources[1].visible = true;
  require(batch.prepare(sources, cache) && batch.positions().handle == originalPositions && batch.indexCount() == 3,
          "Camera changes reuse immutable geometry");
  const uint32_t expectedB[]{6, 5, 4};
  require(std::memcmp(batch.indices().mapped, expectedB, sizeof(expectedB)) == 0,
          "Visible index ranges retain the second source's winding");
  const auto tags = static_cast<const uint32_t *>(batch.tags().mapped);
  require(tags[4] == 25 && tags[5] == 25 && tags[6] == 25,
          "First visibility initializes every tag even when the requested tag is unchanged");
  sources[1].vertexTag = 32;
  require(batch.prepare(sources, cache) && tags[4] == 32 && batch.indexCount() == 3 &&
              std::memcmp(batch.indices().mapped, expectedB, sizeof(expectedB)) == 0,
          "A tag-only change preserves the visible draw and winding");
  require(batch.prepare(sources, cache) && batch.indexCount() == 3 && batch.visibleSources() == 1,
          "An unchanged fenced slot retains its uploaded draw counts");
  sources[1].visible = false;
  require(batch.prepare(sources, cache) && batch.indexCount() == 0 && batch.visibleSources() == 0 &&
              batch.prepare(sources, cache) && batch.indexCount() == 0,
          "A cached empty visibility set cannot replay stale triangles");
  const uint32_t identityTag = depth_batch::identityTransform | depth_batch::rejectBackfaces;
  sources[1].vertexTag = identityTag;
  require(batch.prepare(sources, cache) && batch.indexCount() == 0 && tags[4] == 32,
          "Hidden geometry defers its tag upload");
  sources[1].visible = true;
  require(batch.prepare(sources, cache) && batch.indexCount() == 3 && tags[4] == identityTag,
          "Visibility restoration refreshes the identity and culling tag without rebuilding geometry");
  sources[0].visible = true;
  const uint32_t expectedBoth[]{0, 2, 1, 2, 3, 1, 6, 5, 4};
  require(batch.prepare(sources, cache) && batch.indexCount() == 9 && batch.visibleSources() == 2 &&
              std::memcmp(batch.indices().mapped, expectedBoth, sizeof(expectedBoth)) == 0,
          "Adjacent visible ranges preserve source order and winding");
  {
    depth_batch::Batch::GeometryCache indirectCache;
    depth_batch::Batch indirect(fixture.physical, fixture.device, depth_batch::Batch::maximumBytes, 2);
    auto masked = sources;
    masked[0].visible = false;
    require(indirect.prepare(masked, indirectCache) && indirect.indirectCount() == 2 && indirect.indexCount() == 3 &&
                std::memcmp(indirect.indices().mapped, expectedBoth, sizeof(expectedBoth)) == 0,
            "Indirect batches retain the full ordered index stream");
    const auto *flags = static_cast<const uint32_t *>(indirect.visibility().mapped);
    require(flags[0] == 0 && flags[1] == 1, "The GPU receives current visibility for every resident source");
    masked[0].visible = true;
    masked[1].visible = false;
    const auto resident = indirect.indices().handle;
    require(indirect.prepare(masked, indirectCache) && indirect.indices().handle == resident &&
                flags[0] == 1 && flags[1] == 0 && indirect.indexCount() == 6,
            "Visibility updates do not rewrite or replace the resident index stream");
    depth_batch::Batch limitedIndirect(fixture.physical, fixture.device, depth_batch::Batch::maximumBytes, 1);
    require(limitedIndirect.prepare(masked, indirectCache) && limitedIndirect.indirectCount() == 0 &&
                std::memcmp(limitedIndirect.indices().mapped, expectedA, sizeof(expectedA)) == 0,
            "A device draw-count limit retains the direct batch path");
    masked[1].frustumBounds = depth_batch::FrustumBounds{{-1, -1, -1}, {1, 1, 1}};
    masked[1].rasterVisible = true;
    require(indirect.prepare(masked, indirectCache) && indirect.frustumSources() == 1 &&
                static_cast<const uint32_t *>(indirect.visibility().mapped)[1] == 2,
            "The GPU receives a frustum candidate independently of CPU camera visibility");
    masked[1].rasterVisible = false;
    require(indirect.prepare(masked, indirectCache) &&
                static_cast<const uint32_t *>(indirect.visibility().mapped)[1] == 0,
            "The adapter's hidden flag suppresses a GPU frustum candidate");
  }
  {
    depth_batch::Batch sibling(fixture.physical, fixture.device);
    auto next = sources;
    next[0].visible = false;
    next[1].vertexTag = 43;
    require(sibling.prepare(next, cache) && sibling.positions().handle == originalPositions &&
                sibling.indexCount() == 3 && batch.indexCount() == 9 &&
                static_cast<const uint32_t *>(sibling.tags().mapped)[4] == 43 && tags[4] == identityTag,
            "Fenced slots share positions and keep independent visibility and tags");
    next[0].vertexOffset = 0;
    require(sibling.prepare(next, cache) && sibling.positions().handle != originalPositions &&
                batch.positions().handle == originalPositions &&
                std::memcmp(batch.indices().mapped, expectedBoth, sizeof(expectedBoth)) == 0,
            "A changed layout publishes new positions while another slot retains its generation");
  }
  depth_batch::Batch limited(fixture.physical, fixture.device, 32);
  require(!limited.prepare(sources, cache) && limited.indexCount() == 0 && limited.bytes() == 0,
          "A bounded batch declines entirely before truncating geometry");
  auto malformed = sources;
  malformed[0].vertexOffset = -9;
  require(!batch.prepare(malformed, cache) && batch.indexCount() == 0 && batch.bytes() == 0,
          "Invalid signed offsets retain the ordinary draw fallback");
  malformed = sources;
  malformed[0].indexCount = 5;
  require(!batch.prepare(malformed, cache), "Partial triangle lists cannot create cross-source triangles");
  require(batch.prepare(sources, cache), "A valid source set recovers after rejection");
  limited.prepare({}, cache);
  std::weak_ptr<Mesh> retained = a;
  sources = {};
  malformed = {};
  a.reset(); b.reset();
  require(!retained.expired(), "Cached immutable geometry retains its source owners");
  require(!batch.prepare({}, cache) && batch.bytes() == 0 && retained.expired(),
          "An empty source set releases old map owners after the slot fence");
  require(validationErrors == 0, "Depth-batch buffers are validation clean");
  std::puts("Depth batch: exact positions, winding, culling, frame indices, budgets and ownership passed");
} catch (const std::exception &error) {
  std::fprintf(stderr, "Depth batch fixture: %s\n", error.what());
  return 1;
} catch (VkResult error) {
  std::fprintf(stderr, "Depth batch Vulkan: %d\n", int(error));
  return 1;
}
