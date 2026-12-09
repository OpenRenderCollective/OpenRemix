#pragma once
#include "forward/resources.h"
#include "forward/shadows/plan.h"
#include <functional>

namespace remix::forward::shadows {
  // A shadow map's layers: the frozen bake's casters, live casters at rest
  // (SettledCasters), and those moving. The moving layer is sampled by every
  // receiver, the static one only by those without baked visibility, so the
  // settled layer is not sampled: each moving layer starts as its copy.
  enum class Layer { Static, Settled, Moving };
  // Copies depth layers of one image (sampled, depth read-only) to another's;
  // the copies are left as depth attachments for a loading render pass.
  void copyDepthLayers(VkCommandBuffer command, VkImage source, uint32_t sourceLayer, VkImage destination,
                       uint32_t destinationLayer, uint32_t count, uint32_t resolution);
  // Queue-ordered shared targets. The owner destroys these only after the
  // renderer's outstanding fences; each layer is initialized before sampling.
  class Maps {
  public:
    ~Maps();
    // Self-only casters need no frozen layer; staticView() is then null.
    // A loading pass (compatible with pass) adds the settled layer.
    void initialize(VkPhysicalDevice physical, VkDevice device, VkRenderPass pass, uint32_t count,
                    uint32_t resolution, bool staticCache = true, VkRenderPass loadPass = VK_NULL_HANDLE);
    using Draw = std::function<void(uint32_t slot, uint32_t face, Layer layer)>;
    void record(VkCommandBuffer command, const Selection &selection, const Draw &draw,
                std::span<const bool> movingDirty = {}, std::span<const bool> settledDirty = {});
    VkImageView staticView() const { return m_static.view; }
    VkImageView dynamicView() const { return m_dynamic.view; }
    uint64_t memoryBytes() const { return m_static.bytes + m_dynamic.bytes + m_settled.bytes; }

  private:
    VkDevice m_device = VK_NULL_HANDLE;
    VkRenderPass m_pass = VK_NULL_HANDLE, m_loadPass = VK_NULL_HANDLE;
    uint32_t m_count = 0, m_resolution = 1, m_layers = faces;
    uint32_t m_staticTargets = 0, m_dynamicTargets = 0, m_settledTargets = 0;
    bool m_initialized = false;
    Image m_static, m_dynamic, m_settled;
    std::vector<VkImageView> m_views;
    std::vector<VkFramebuffer> m_targets;
    void initializeLayouts(VkCommandBuffer command);
  };
} // namespace remix::forward::shadows
