#include "pathtrace/gpu.h"
#include "pathtrace/shader_code.h"
#include "runtime/pipelines.h"

#include <algorithm>

namespace remix {
  using namespace trace::detail;

  void PathTracer::setXrEyes(const XrEyes &eyes) {
    m_gpu->xrEyes.request = eyes;
    m_gpu->xrEyes.traced = {};
  }

  PathTracer::XrEyeTrace PathTracer::xrEyeTrace() const { return m_gpu->xrEyes.traced; }

  // Each eye's pixels traced from the eye (pathtrace.comp XR_EYE_PASS): the
  // surface it sees and that surface's cached light. After the cache's update
  // and resolve, so it reads this frame's entries.
  void PathTracer::Gpu::recordXrEyes(VkCommandBuffer command) {
    auto &x = xrEyes;
    x.traced = {};
    const auto request = x.request;
    x.request.active = false; // one frame per request
    if (!request.active || !request.width || !request.height || !sharc.stats.active)
      return;
    if (!x.pipeline && !x.pipelineFailed) {
      try {
        if (!x.layout) {
          // The trace set, and the eye's constants after the features word.
          const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, featuresOffset, 128 - featuresOffset};
          const VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                .setLayoutCount = 1,
                                                .pSetLayouts = &setLayout,
                                                .pushConstantRangeCount = 1,
                                                .pPushConstantRanges = &push};
          const VkResult result = pipeline::createPipelineLayout(device, &info, nullptr, &x.layout);
          if (result != VK_SUCCESS)
            throw result;
        }
        createLightingPipelines({{trace::Stage::sharcXrEye, x.layout, &x.pipeline, false, false, false, false}});
      } catch (VkResult error) {
        // Still compiling in the background: retry on a later frame.
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (error != VK_NOT_READY)
          x.pipelineFailed = true;
      }
    }
    if (!x.pipeline)
      return;
    const VkDeviceSize eyeBytes = VkDeviceSize(request.width) * request.height * 16;
    const VkDeviceSize bytes = eyeBytes * 2 + 16;
    if (!x.texels || x.texels->size < bytes) {
      try {
        x.texels = buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        vkCmdFillBuffer(command, x.texels->handle, 0, VK_WHOLE_SIZE, 0);
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        x.texels.reset();
        return;
      }
    }
    gpu::GpuScope scope(command, "OpenXR eye visibility", request.width * 2, request.height);
    // The previous frames' resolves read and count into these.
    barrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    x.slot ^= 1;
    vkCmdFillBuffer(command, x.texels->handle, eyeBytes * 2 + x.slot * 8, 8, 0);
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, x.layout, 0, 1, &set, 0, nullptr);
    bindTrace(command, x.pipeline, x.layout, defaultFeatures);
    for (uint32_t eye = 0; eye < 2; ++eye) {
      struct {
        float worldFromClip[16];
        float position[4];
        uint32_t target[4];
      } push{};
      static_assert(sizeof(push) == 128 - 32);
      std::copy_n(request.worldFromClip[eye], 16, push.worldFromClip);
      std::copy_n(request.position[eye], 3, push.position);
      const VkDeviceAddress address = x.texels->address + eyeBytes * eye;
      push.target[0] = request.width;
      push.target[1] = request.height;
      push.target[2] = uint32_t(address);
      push.target[3] = uint32_t(address >> 32);
      vkCmdPushConstants(command, x.layout, VK_SHADER_STAGE_COMPUTE_BIT, 32, sizeof(push), &push);
      vkCmdDispatch(command, (request.width + 7) / 8, (request.height + 7) / 8, 1);
      x.traced.eyes[eye] = address;
    }
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    x.traced.calibration = x.texels->address + eyeBytes * 2;
    x.traced.stride = request.width;
    x.traced.slot = x.slot;
  }
} // namespace remix
