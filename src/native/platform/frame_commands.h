#pragma once
#include <cstdlib>
#include <vulkan/vulkan.h>

namespace remix::gpu {
  // How a frame's command buffers begin. Each is submitted once, but on NVIDIA
  // they are declared reusable. Seen with driver 621.14 (RTX 5080, Windows):
  // the driver tries out frames split over two of its own queues, some 57
  // frames at a time, and now and then the two halves never finish. The GPU
  // goes idle in mid-frame, in any pass, without a device loss or an event.
  // Frames in reusable buffers are not split. REMIX_FRAME_SPLIT=1 leaves
  // splitting to the driver, to try a newer one.
  inline VkCommandBufferUsageFlags frameCommandUsage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

  // With the device created, before anything is recorded.
  inline void chooseFrameCommandUsage(uint32_t vendor) {
    const char *split = std::getenv("REMIX_FRAME_SPLIT");
    frameCommandUsage = vendor == 0x10de && !(split && split[0] == '1') ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT
                                                                        : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  }
} // namespace remix::gpu
