#pragma once
#include "physics/flow_simulation.h"
#include <memory>
#include <vector>
#include <vulkan/vulkan.h>

// The buffers Flow writes its bricks of smoke and fire to: the renderer's
// memory, shared with Flow's own Vulkan device on the same GPU, so that the
// bricks never leave it.
namespace remix {
  class FlowTargets {
  public:
    // device: made with the extension `extension` names.
    FlowTargets(VkPhysicalDevice physical, VkDevice device) : m_physical(physical), m_device(device) {}
    static const char *extension();
    // One of at least `bytes` that nobody holds, or none: all are in use, or
    // memory cannot be shared here (then never again).
    physics::FlowTarget acquire(uint64_t bytes);
    // Lets go of those nobody holds.
    void trim();
    bool failed() const { return m_failed; }

  private:
    struct Slot;
    VkPhysicalDevice m_physical;
    VkDevice m_device;
    std::vector<std::shared_ptr<Slot>> m_slots;
    uint64_t m_next = 1;
    bool m_failed = false;
  };
} // namespace remix
