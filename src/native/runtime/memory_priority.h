#pragma once

#include <vulkan/vulkan.h>

// Residency priority for render targets (VK_EXT_memory_priority). Once the
// process is over its video memory budget, Windows demotes allocations to
// system memory, lowest priority first; a render target demoted this way made
// the raster G-buffer ~10x slower (and left it so until the targets were
// recreated). Render targets ask for the top priority so material textures,
// buffers and the host's own allocations (default 0.5) give way first.
namespace remix::memory {
  // Set at device creation when the extension and its feature are enabled.
  inline bool g_priorityEnabled = false;

  struct RenderTargetPriority {
    VkMemoryPriorityAllocateInfoEXT info{.sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
                                         .pNext = nullptr,
                                         .priority = 1.0f};
    // The allocate info's pNext with this priority chained in front (when enabled).
    const void *chain(const void *next) {
      if (!g_priorityEnabled)
        return next;
      info.pNext = next;
      return &info;
    }
  };
} // namespace remix::memory
