#include "forward/gpu.h"
#include "forward/shaders/embedded.h"
#include "platform/gpu_timers.h"
#include "runtime/pipelines.h"
#include <cassert>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <string_view>

namespace remix::forward {
  namespace {
    struct VisibilitySettings {
      Matrix camera;
      VkExtent2D extent;
      uint32_t boundCount;
      uint32_t firstTemplate;
    };
    static_assert(sizeof(VisibilitySettings) == 80);
    constexpr uint32_t tileSize = 32;
    constexpr uint32_t cullGroupSize = 64;
    uint32_t groups(uint32_t count, uint32_t size) { return (count + size - 1) / size; }
  }

  void Renderer::Gpu::prepareResidentOpaque() {
    if (!residentOpaquePipeline) return;
    auto &frame = frames[slot];
    const auto bake = baking->volume();
    for (auto &draw : frame.commands) {
      if (!draw.captured || !draw.opaqueDepth || draw.source.surface->bonesPerVertex != 0 ||
          draw.source.classification != REMIXAPI_INSTANCE_STATIC_EXT) continue;
      const auto *mapped = draw.lightmap;
      const size_t family = mapped != nullptr;
      if (mapped && (!bake || !mapped->fullyMapped || draw.receiverRuns().size() > 1))
        continue;
      if (!residentColorUseArena) {
        draw.residentRange = opaque_batch::Arena::Range{
            mapped ? 0 : draw.source.firstIndex, mapped ? 0 : draw.source.vertexOffset};
        continue;
      }
      const auto owner = mapped ? std::static_pointer_cast<const void>(bake) :
                                  std::static_pointer_cast<const void>(draw.geometry);
      residentOpaqueScratch[family].push_back({
          mapped ? mapped->vertices.get() : draw.geometry->vertices.get(),
          mapped ? mapped->indices.get() : draw.geometry->indices.get(),
          mapped ? 0 : draw.source.firstIndex, mapped ? mapped->count : draw.count,
          mapped ? 0 : draw.source.vertexOffset, owner});
      residentOpaqueDrawScratch[family].push_back(&draw);
    }
    const uint32_t strides[] = {sizeof(scene::Vertex), sizeof(lightmap::Vertex)};
    for (size_t family = 0; family < frame.residentOpaque.size(); ++family) {
      auto &arena = frame.residentOpaque[family];
      auto &sources = residentOpaqueScratch[family];
      auto &draws = residentOpaqueDrawScratch[family];
      auto &rejected = residentOpaqueRejected[family];
      if (sources.empty()) {
        arena.reset();
        rejected.clear();
      } else if (!arena || !arena->matches(sources)) {
        arena = residentOpaqueCache[family].lock();
        if (!arena || !arena->matches(sources)) {
          arena.reset();
          if (sources != rejected) {
            try {
              arena = opaque_batch::Arena::build(physical, device, strides[family], sources);
            } catch (VkResult error) {
              if (error != VK_ERROR_OUT_OF_HOST_MEMORY && error != VK_ERROR_OUT_OF_DEVICE_MEMORY)
                throw;
            } catch (const std::bad_alloc &) {
              // The old per-mesh submission already owns everything it needs.
            }
            if (arena) {
              rejected.clear();
              residentOpaqueCache[family] = arena;
            } else rejected.assign(sources.begin(), sources.end());
          }
        }
      }
      if (arena)
        for (size_t i = 0; i < draws.size(); ++i) draws[i]->residentRange = arena->range(i);
      sources.clear();
      draws.clear();
    }
  }

  void Renderer::Gpu::createOpaqueVisibility() {
    VkDescriptorSetLayoutBinding bindings[4]{};
    for (uint32_t i = 0; i < 4; ++i)
      bindings[i] = {i, i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER :
          VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = bindings};
    check(pipeline::createDescriptorSetLayout(device, &setInfo, nullptr, &visibilitySetLayout));
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VisibilitySettings)};
    const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &visibilitySetLayout, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push};
    check(pipeline::createPipelineLayout(device, &layoutInfo, nullptr, &visibilityLayout));
    auto compute = [&](const uint32_t *code, size_t bytes, const VkSpecializationInfo *specialization = nullptr) {
      const auto shader = shaderModule(device, code, bytes);
      const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main",
                    .pSpecializationInfo = specialization}, .layout = visibilityLayout};
      VkPipeline result = VK_NULL_HANDLE;
      const auto status = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
      pipeline::destroyShaderModule(device, shader, nullptr);
      check(status);
      return result;
    };
    const char *clusterMode = std::getenv("REMIX_DEBUG_CLUSTER_AFTER_DEPTH");
    const bool collectCoveredDepth = clusterMode && std::string_view(clusterMode) != "full";
    if (collectCoveredDepth) {
      const VkDescriptorSetLayout clusterSets[] = {sceneLayout, visibilitySetLayout};
      const VkPipelineLayoutCreateInfo clusterLayoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
          .setLayoutCount = 2, .pSetLayouts = clusterSets};
      check(pipeline::createPipelineLayout(device, &clusterLayoutInfo, nullptr, &coveredClusterLayout));
      const auto clusterShaderModule = shaderModule(device, clusterCoveredShader, sizeof(clusterCoveredShader));
      const VkComputePipelineCreateInfo clusterInfo{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = clusterShaderModule, .pName = "main"},
          .layout = coveredClusterLayout};
      const auto clusterResult = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &clusterInfo, nullptr,
                                                                 &coveredClusterPipeline);
      pipeline::destroyShaderModule(device, clusterShaderModule, nullptr);
      check(clusterResult);
    }
    const uint32_t specialization[] = {uint32_t(samples), uint32_t(collectCoveredDepth)};
    const VkSpecializationMapEntry entries[] = {
        {0, 0, sizeof(uint32_t)}, {1, sizeof(uint32_t), sizeof(uint32_t)}};
    const bool singleSample = samples == VK_SAMPLE_COUNT_1_BIT;
    const VkSpecializationInfo tileInfo{singleSample ? 1u : 2u, entries + uint32_t(singleSample),
                                        sizeof(specialization), specialization};
    tileDepthPipeline = singleSample
        ? compute(opaqueTilesSingleShader, sizeof(opaqueTilesSingleShader), &tileInfo)
        : compute(opaqueTilesShader, sizeof(opaqueTilesShader), &tileInfo);
    gpuOpaqueCommands = std::getenv("REMIX_DEBUG_FORWARD_GPU_OPAQUE_COMMANDS") != nullptr;
    visibilityPipeline = gpuOpaqueCommands ? compute(opaqueEmitShader, sizeof(opaqueEmitShader))
                                          : compute(opaqueCullShader, sizeof(opaqueCullShader));
    allocateVisibilitySets();
  }

  // The selected view's frames' sets (a second view has its own pool).
  void Renderer::Gpu::allocateVisibilitySets() {
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, gpuFrameCount},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, gpuFrameCount * 3}};
    const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = gpuFrameCount, .poolSizeCount = 2, .pPoolSizes = sizes};
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &visibilityPool));
    const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = visibilityPool, .descriptorSetCount = 1, .pSetLayouts = &visibilitySetLayout};
    for (auto &frame : frames)
      check(vkAllocateDescriptorSets(device, &allocation, &frame.visibilitySet));
  }

  uint32_t Renderer::Gpu::prepareOpaqueVisibility(Statistics::CpuRecording::OpaqueVisibility &visibility) {
    auto &frame = frames[slot];
    // Small submissions use direct draws and need no indirect command list.
    static const size_t minimumVisibilityDraws = std::getenv("REMIX_DEBUG_FORCE_OPAQUE_VISIBILITY") ? 1 : 256;
    // At 4K with measured water, direct submission avoids an extra
    // depth-to-color split before the later water pass reads those attachments.
    static const bool keepVisibility = std::getenv("REMIX_DEBUG_KEEP_WATER_OPAQUE_VISIBILITY") != nullptr;
    if (!keepVisibility && samples == VK_SAMPLE_COUNT_4_BIT && largeOpaqueTarget() && waterPass &&
        std::any_of(frame.waterCommands.begin(), frame.waterCommands.end(),
                    [](const auto &draw) { return draw.cameraVisible; }))
      return 0;
    if (!opaqueResumePass || frame.rayInputs.diffuse || frame.visibleOpaqueRanges < minimumVisibilityDraws ||
        !frame.visibleOpaqueBounds ||
        frame.visibleOpaqueRanges > maxStorageBufferRange / sizeof(VkDrawIndexedIndirectCommand))
      return 0;
    const size_t rangeCount = frame.visibleOpaqueRanges;
    const auto columns = groups(extent.width, tileSize), rows = groups(extent.height, tileSize);
    const VkDeviceSize tilesBytes = VkDeviceSize(columns) * rows * sizeof(Vec4);
    const size_t boundCapacity = gpuOpaqueCommands ? rangeCount : frame.visibleOpaqueBounds;
    const auto boundsBytes = sizeof(VisibilityBounds) * boundCapacity;
    const auto commandsBytes = sizeof(VkDrawIndexedIndirectCommand) * rangeCount;
    const auto indirectBytes = commandsBytes * (gpuOpaqueCommands ? 2 : 1);
    // Oversized submissions can still use ordinary depth and color draws.
    if (tilesBytes > maxStorageBufferRange || boundsBytes > maxStorageBufferRange ||
        indirectBytes > maxStorageBufferRange || boundCapacity > uint64_t(maxComputeGroupsX) * cullGroupSize)
      return 0;
    prepareResidentOpaque();
    const auto ensureVisibilityBuffer = [&](std::unique_ptr<Buffer> &buffer, VkDeviceSize bytes,
                                            VkBufferUsageFlags usage, Buffer::Memory memory) {
      if (buffer && buffer->capacity >= bytes) return;
      frame.visibilityDescriptorsCurrent = false;
      ensure(buffer, bytes, usage, memory);
    };
    ensureVisibilityBuffer(frame.visibilityTiles, tilesBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                           Buffer::Memory::Device);
    if (!frame.visibilityBounds || frame.visibilityBounds->capacity < boundsBytes)
      frame.uploadedVisibilityBounds.clear();
    if (!frame.indirectDraws || frame.indirectDraws->capacity < indirectBytes)
      frame.uploadedOpaqueTemplates.clear();
    ensureVisibilityBuffer(frame.visibilityBounds, boundsBytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Buffer::Memory::Host);
    ensureVisibilityBuffer(frame.indirectDraws, indirectBytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                           Buffer::Memory::Host);
    // The frame slot fence has retired. The ordinary path seeds its commands
    // in place. The GPU-emitted path keeps an unmodified template range after
    // the output range and only republishes its inputs when they change.
    const auto seedStarted = std::chrono::steady_clock::now();
    auto *bounds = static_cast<std::byte *>(frame.visibilityBounds->mapped);
    auto *commands = static_cast<std::byte *>(frame.indirectDraws->mapped);
    if (gpuOpaqueCommands) {
      visibilityBoundsScratch.resize(boundCapacity);
      opaqueTemplatesScratch.resize(rangeCount);
      bounds = reinterpret_cast<std::byte *>(visibilityBoundsScratch.data());
      commands = reinterpret_cast<std::byte *>(opaqueTemplatesScratch.data());
    }
    uint32_t boundCount = 0, commandCount = 0;
    for (const auto &draw : frame.commands) {
      if (!draw.cameraVisible) continue;
      const auto firstCommand = commandCount;
      draw.forEachIndexRange(true, [&](VkDrawIndexedIndirectCommand range, auto) {
        assert(commandCount < rangeCount);
        if (draw.residentRange) {
          const auto originalFirst = draw.lightmap ? 0 : draw.source.firstIndex;
          range.firstIndex = draw.residentRange->firstIndex + (range.firstIndex - originalFirst);
          range.vertexOffset = draw.residentRange->vertexOffset;
          range.firstInstance = residentColorPushIndex || residentColorDrawId ? 0 : draw.index;
        }
        std::memcpy(commands + size_t(commandCount++) * sizeof(range), &range, sizeof(range));
      });
      // Receiver runs occupy a contiguous range under one conservative bound.
      // A draw without a bound still emits commands and stays visible.
      const auto &box = draw.worldBounds;
      if (box.valid || gpuOpaqueCommands) {
        const VisibilityBounds bound{box.valid ? box.minimum : Vec3{1, 1, 1}, firstCommand,
            box.valid ? box.maximum : Vec3{-1, -1, -1}, commandCount - firstCommand};
        assert(boundCount < boundCapacity);
        std::memcpy(bounds + size_t(boundCount++) * sizeof(bound), &bound, sizeof(bound));
      }
    }
    assert((gpuOpaqueCommands || boundCount == frame.visibleOpaqueBounds) && commandCount == rangeCount);
    if (gpuOpaqueCommands) {
      frame.opaqueTemplateOffset = uint32_t(frame.indirectDraws->capacity / (2 * sizeof(VkDrawIndexedIndirectCommand)));
      visibilityBoundsScratch.resize(boundCount);
      const auto publish = [](Buffer &buffer, auto &current, auto &previous, size_t offset) -> uint64_t {
        const auto bytes = std::as_bytes(std::span(current));
        if (current.size() == previous.size() && std::memcmp(bytes.data(), previous.data(), bytes.size()) == 0)
          return 0;
        // The mirror describes successfully flushed bytes only.
        previous.clear();
        buffer.write(bytes.data(), bytes.size(), offset);
        previous.swap(current);
        return bytes.size();
      };
      visibility.boundsBytes = publish(*frame.visibilityBounds, visibilityBoundsScratch,
                                       frame.uploadedVisibilityBounds, 0);
      visibility.indirectBytes = publish(*frame.indirectDraws, opaqueTemplatesScratch, frame.uploadedOpaqueTemplates,
          size_t(frame.opaqueTemplateOffset) * sizeof(VkDrawIndexedIndirectCommand));
      visibility.gpuCommands = commandCount;
    } else {
      frame.visibilityBounds->flush();
      frame.indirectDraws->flush();
      visibility.boundsBytes = boundsBytes;
      visibility.indirectBytes = commandsBytes;
    }
    visibility.seedMilliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - seedStarted).count();
    // The depth target and sampler live as long as this renderer. Buffer
    // contents change per frame, but descriptors only change on allocation.
    if (frame.visibilityDescriptorsCurrent) return boundCount;
    const VkDescriptorImageInfo depthInfo{sampler, depth->view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo buffers[] = {frame.visibilityTiles->descriptor(),
        frame.visibilityBounds->descriptor(), frame.indirectDraws->descriptor()};
    VkWriteDescriptorSet writes[4] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.visibilitySet, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &depthInfo}};
    for (uint32_t i = 1; i < 4; ++i)
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = frame.visibilitySet, .dstBinding = i, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[i - 1]};
    vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
    frame.visibilityDescriptorsCurrent = true;
    return boundCount;
  }

  void Renderer::Gpu::recordOpaqueVisibility(VkCommandBuffer command, uint32_t boundCount) {
    const auto &frame = frames[slot];
    gpu::GpuScope time(command, "Forward+ opaque visibility", extent);
    const VisibilitySettings push{frame.data.camera, extent, boundCount, frame.opaqueTemplateOffset};
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, visibilityLayout, 0, 1,
                            &frame.visibilitySet, 0, nullptr);
    vkCmdPushConstants(command, visibilityLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, tileDepthPipeline);
    vkCmdDispatch(command, groups(extent.width, tileSize), groups(extent.height, tileSize), 1);
    VkMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, visibilityPipeline);
    vkCmdDispatch(command, groups(push.boundCount, cullGroupSize), 1, 1);
    barrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
  }
}
