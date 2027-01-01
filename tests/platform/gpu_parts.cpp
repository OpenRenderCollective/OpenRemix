// The parts between passes (rtx.native.gpuPassTimerParts), on a recorder whose
// Vulkan calls are the ones below: the clock moves one tick per command.
#include "platform/gpu_timers.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
  std::vector<uint64_t> g_queries;
  uint64_t g_clock = 0;
  uint32_t g_reset = 0, g_stamps = 0;
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
} // namespace

extern "C" {
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(VkPhysicalDevice, VkPhysicalDeviceProperties *p) {
  p->limits.timestampPeriod = 1e6f; // a tick is a millisecond
}
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice, uint32_t *count,
                                                                    VkQueueFamilyProperties *p) {
  *count = 1;
  if (p)
    p->timestampValidBits = 64;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char *) { return nullptr; }
VKAPI_ATTR VkResult VKAPI_CALL vkCreateQueryPool(VkDevice, const VkQueryPoolCreateInfo *info,
                                                 const VkAllocationCallbacks *, VkQueryPool *pool) {
  g_queries.assign(info->queryCount, 0);
  *pool = VkQueryPool(1);
  return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyQueryPool(VkDevice, VkQueryPool, const VkAllocationCallbacks *) {}
VKAPI_ATTR void VKAPI_CALL vkCmdResetQueryPool(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t count) {
  g_reset = count;
}
VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t query) {
  require(query < g_reset, "Only queries that were reset are written");
  g_queries[query] = ++g_clock;
  ++g_stamps;
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetQueryPoolResults(VkDevice, VkQueryPool, uint32_t, uint32_t count, size_t, void *out,
                                                     VkDeviceSize, VkQueryResultFlags) {
  for (uint32_t i = 0; i < count; ++i) {
    static_cast<uint64_t *>(out)[2 * i] = g_queries[i];
    static_cast<uint64_t *>(out)[2 * i + 1] = 1;
  }
  return VK_SUCCESS;
}
// (gpu_markers.h, which records nothing without its extension.)
VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *,
                                              VkBuffer *) {
  return VK_ERROR_FEATURE_NOT_PRESENT;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks *) {}
VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements(VkDevice, VkBuffer, VkMemoryRequirements *) {}
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *) {}
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *,
                                                VkDeviceMemory *) {
  return VK_ERROR_FEATURE_NOT_PRESENT;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) {}
VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {
  return VK_ERROR_FEATURE_NOT_PRESENT;
}
VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags,
                                           void **) {
  return VK_ERROR_FEATURE_NOT_PRESENT;
}
VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice, VkDeviceMemory) {}
}

namespace {
  using namespace remix::gpu;
  const auto command = VkCommandBuffer(8);
  // The frame below, read back.
  FrameTimings frame(GpuTimers &timers, bool parts, uint32_t barriers = 1) {
    g_stamps = 0;
    timers.beginFrame(command, 0, true, 1, {}, {}, false, parts);
    {
      GpuScope tracer(command, "Path tracer: barriers, copies, other");
      area("light cache");
      {
        GpuScope pass(command, "SHARC update (trace)");
        GpuPart inside(command, "Barrier"); // the pass's own
      }
      for (uint32_t i = 0; i < barriers; ++i)
        GpuPart between(command, "Barrier");
      area(nullptr);
      {
        GpuPart copy(command, "Copy");
        GpuPart inside(command, "Barrier"); // the part's own
      }
      GpuScope last(command, "SHARC resolve (entries)");
    }
    timers.endFrame(command);
    timers.beginFrame(command, 0, false, 2, {}, {}, true); // reads the slot's frame
    require(timers.finished(), "The frame is read");
    return *timers.finished();
  }
  bool named(const PassTiming &pass, const char *name) { return !std::strcmp(pass.name, name); }
} // namespace

int main() {
  GpuTimers timers;
  timers.initialize(VkPhysicalDevice(8), VkDevice(8), 0);
  const auto plain = frame(timers, false);
  require(plain.passes.size() == 3 && g_stamps == 8 && g_reset == GpuTimers::passQueries,
          "Without the setting: the passes alone, and no more queries than before");
  const auto parts = frame(timers, true);
  require(parts.passes.size() == 5 && g_stamps == 12 && g_reset == GpuTimers::queryCount, "Two parts more");
  require(named(parts.passes[1], "SHARC update (trace)") && named(parts.passes[2], "Barrier (light cache)") &&
              named(parts.passes[3], "Copy") && named(parts.passes[4], "SHARC resolve (entries)"),
          "Kind and area, in recording order");
  double all = parts.untimedMilliseconds;
  for (const auto &pass : parts.passes)
    all += pass.selfMilliseconds;
  require(std::abs(all - parts.frameMilliseconds) < 1e-9, "Nothing is counted twice or lost");
  // (Every stamp is a tick: four ranges inside leave five gaps.)
  require(parts.passes[0].selfMilliseconds == 5 && parts.passes[2].depth == 1, "The parts leave the tracer's own time");
  const auto full = frame(timers, true, GpuTimers::maxParts + 10);
  // (Without the copy, the barrier in it is between passes too.)
  require(full.truncated == 12 && named(full.passes.back(), "SHARC resolve (entries)"),
          "Parts without a place are counted, and take none from the passes");
  {
    GpuPart none(command, "Barrier"); // no frame is recorded
    require(!timing(), "No recorder");
  }
  timers.shutdown();
}
