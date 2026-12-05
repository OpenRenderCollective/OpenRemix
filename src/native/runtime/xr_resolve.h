#pragma once
// The OpenXR eyes from the traced center view (upscale/shaders/xr_eye.frag).
//
// Recorded once the frame's world and view-model layers are in the target
// (before the HUD): the target is copied, then each eye's acquired swapchain
// image is drawn whole by reprojecting the copy with the scene's depth.
#include "runtime/xr_session.h"

#include <vulkan/vulkan.h>

#include <array>
#include <vector>

namespace remix::xr {
  struct ResolveParams {
    scene::Matrix centerCamera{};        // clip from world, Vulkan Y
    std::array<scene::Matrix, 2> eyes{}; // clip from world, Vulkan Y
    std::array<std::array<float, 3>, 2> eyePositions{};
    float depthTerms[2] = {0, 1}; // depth = a + b / w
    float nearDistance = 1;       // units
    float tolerance = .03f;
    uint32_t mode = 0;   // 2: tint the filled pixels
    bool mirror = false; // blit the eyes into the target's halves
    // The eyes' own camera rays (PathTracer::XrEyeTrace; 0: not traced).
    std::array<VkDeviceAddress, 2> eyeTexels{};
    VkDeviceAddress calibration = 0; // 0: no exposure calibration
    uint32_t stride = 0, slot = 0;
  };

  class Resolve {
  public:
    Resolve() = default;
    ~Resolve() { destroy(); }
    Resolve(const Resolve &) = delete;
    Resolve &operator=(const Resolve &) = delete;

    // Throws VkResult.
    void create(VkPhysicalDevice physical, VkDevice device, const std::array<EyeTarget, 2> &targets, uint32_t slots,
                VkFormat centerFormat, VkExtent2D centerExtent);
    void destroy();
    bool matches(VkFormat centerFormat, VkExtent2D centerExtent) const {
      return m_device && centerFormat == m_centerFormat && centerExtent.width == m_centerExtent.width &&
             centerExtent.height == m_centerExtent.height;
    }

    // Outside a render pass. `target` (the frame's colour, in `layout`) is
    // left in `layout`; `depth` is the scene's depth copy (shader read-only).
    void record(VkCommandBuffer command, uint32_t slot, VkImage target, VkImageLayout layout,
                const VkDescriptorImageInfo &depth, const std::array<uint32_t, 2> &images, const ResolveParams &params);

    // Each eye rendered on its own (Forward+ stereo): `sources` (the eyes'
    // images, the center's format and size, in `layout`, left in it) drawn
    // into the eyes' acquired images as they are.
    void recordViews(VkCommandBuffer command, uint32_t slot, const std::array<VkImage, 2> &sources,
                     VkImageLayout layout, const VkDescriptorImageInfo &depth, const std::array<uint32_t, 2> &images);

  private:
    struct Slot {
      VkImage image = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;
      VkDescriptorSet set = VK_NULL_HANDLE;
    };
    struct Eye {
      VkExtent2D extent{};
      std::vector<VkImage> images;
      std::vector<VkImageView> views;
      std::vector<VkFramebuffer> framebuffers;
    };
    VkDevice m_device = VK_NULL_HANDLE;
    VkFormat m_centerFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_centerExtent{};
    std::vector<Slot> m_slots; // per frame slot, then the second eye's per frame slot
    uint32_t m_slotCount = 0;
    std::array<Eye, 2> m_eyes;
    VkRenderPass m_pass = VK_NULL_HANDLE;
    VkSampler m_linear = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
  };
} // namespace remix::xr
