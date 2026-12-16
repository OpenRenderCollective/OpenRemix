#include "forward/gpu.h"
#include "forward/shaders/embedded.h"
#include "platform/gpu_timers.h"
#include "runtime/pipelines.h"
#include <utility>

namespace remix::forward {
  namespace {
    struct DepthBatchSettings {
      std::array<Vec4, 6> clipPlanes;
      uint32_t sourceCount;
    };
    static_assert(sizeof(DepthBatchSettings) == 100);
  }
  void Renderer::Gpu::prepareDepthBatch(std::shared_ptr<const bake::Volume> source,
                                        std::span<const DrawData> materials) {
    if (!depthBatchPipeline || !options.depthPrepass) return;
    auto &frame = frames[slot];
    if (!frame.depthBatch)
      frame.depthBatch = std::make_unique<depth_batch::Batch>(
          physical, device, depth_batch::Batch::maximumBytes, depthBatchIndirectLimit);
    // Borrow the storage by value so an exception also releases owners and
    // draw references from this preparation.
    auto sources = std::move(depthSourceScratch);
    auto draws = std::move(depthDrawScratch);
    const auto identity = scene::identity();
    for (auto &draw : frame.commands) {
      if (!draw.captured || !draw.opaqueDepth || draw.source.surface->bonesPerVertex != 0) continue;
      if (draw.index >= materials.size() || draw.index >= depth_batch::identityTransform) continue;
      const auto *mapped = draw.lightmap;
      if (mapped && !source) continue;
      const auto &material = materials[draw.index];
      const bool untransformed = material.model == identity;
      const uint32_t tag = untransformed
          ? depth_batch::identityTransform | (material.state[3] & depth_batch::rejectBackfaces)
          : draw.index;
      depth_batch::Source depthSource{mapped ? mapped->vertices.get() : draw.geometry->vertices.get(),
          mapped ? mapped->indices.get() : draw.geometry->indices.get(),
          uint32_t(mapped ? sizeof(lightmap::Vertex) : sizeof(scene::Vertex)),
          mapped ? 0 : draw.source.firstIndex, mapped ? mapped->count : draw.count,
          mapped ? 0 : draw.source.vertexOffset, tag,
          draw.cameraVisible,
          mapped ? std::static_pointer_cast<const void>(source) :
                   std::static_pointer_cast<const void>(draw.geometry)};
      if (depthBatchGpuFrustum && untransformed && draw.worldBounds.valid) {
        depthSource.frustumBounds = depth_batch::FrustumBounds{draw.worldBounds.minimum, draw.worldBounds.maximum};
        depthSource.rasterVisible = draw.source.rasterVisible;
      }
      sources.push_back(std::move(depthSource));
      draws.push_back(&draw);
    }
    if (frame.depthBatch->prepare(sources, depthGeometryCache))
      for (auto *draw : draws) draw->depthBatched = true;
    sources.clear();
    draws.clear();
    depthSourceScratch = std::move(sources);
    depthDrawScratch = std::move(draws);
  }

  void Renderer::Gpu::createDepthBatchIndirect() {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (uint32_t i = 0; i < bindings.size(); ++i)
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
    check(pipeline::createDescriptorSetLayout(device, &setInfo, nullptr, &depthBatchIndirectSetLayout));
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DepthBatchSettings)};
    const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &depthBatchIndirectSetLayout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    check(pipeline::createPipelineLayout(device, &layoutInfo, nullptr, &depthBatchIndirectLayout));
    const auto shader = shaderModule(device, depthBatchIndirectShader, sizeof(depthBatchIndirectShader));
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
        .layout = depthBatchIndirectLayout};
    const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr,
                                                         &depthBatchIndirectPipeline);
    pipeline::destroyShaderModule(device, shader, nullptr);
    check(result);
    allocateDepthBatchIndirectSets();
  }

  void Renderer::Gpu::allocateDepthBatchIndirectSets() {
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * gpuFrameCount};
    const VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = gpuFrameCount, .poolSizeCount = 1, .pPoolSizes = &size};
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &depthBatchIndirectPool));
    const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = depthBatchIndirectPool, .descriptorSetCount = 1,
        .pSetLayouts = &depthBatchIndirectSetLayout};
    for (auto &frame : frames)
      check(vkAllocateDescriptorSets(device, &allocation, &frame.depthBatchIndirectSet));
  }

  void Renderer::Gpu::recordDepthBatchIndirect(VkCommandBuffer command) {
    const auto &frame = frames[slot];
    if (!frame.depthBatch || !frame.depthBatch->indexCount()) return;
    const auto &batch = *frame.depthBatch;
    const uint32_t count = batch.indirectCount();
    if (!count) return;
    gpu::GpuScope time(command, batch.frustumSources() ? "Forward+ resident depth frustum" :
                                                        "Forward+ resident depth commands");
    const VkDescriptorBufferInfo buffers[] = {
        batch.indirectRanges().descriptor(), batch.visibility().descriptor(), batch.indirect().descriptor()};
    std::array<VkWriteDescriptorSet, 3> writes{};
    for (uint32_t i = 0; i < writes.size(); ++i)
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.depthBatchIndirectSet,
                   .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                   .pBufferInfo = &buffers[i]};
    vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, depthBatchIndirectPipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, depthBatchIndirectLayout, 0, 1,
                            &frame.depthBatchIndirectSet, 0, nullptr);
    const DepthBatchSettings push{ClipFrustum(frame.data.camera).coefficients(), count};
    vkCmdPushConstants(command, depthBatchIndirectLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (count - 1) / 64 + 1, 1, 1);
    const VkBufferMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = batch.indirect().handle, .offset = 0, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
  }
} // namespace remix::forward
