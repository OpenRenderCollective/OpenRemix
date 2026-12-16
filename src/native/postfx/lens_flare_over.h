#pragma once
#include "scene/display.h"
#include <memory>
#include <vulkan/vulkan.h>

namespace remix::postfx {
  // Lens flares over a finished frame (shaders/lens_flare_over.frag). What a
  // game rasterizes goes onto the tone mapped image, after the composite, and
  // would cover flares added there. This adds them after it, as light: the
  // frame's colours go back through the tone curve and forward again.
  class LensFlareOver {
  public:
    // `post`: postfx::compositeLayout, whose set holds the flares.
    LensFlareOver(VkPhysicalDevice physical, VkDevice device, VkDescriptorSetLayout post);
    ~LensFlareOver();
    // Whether the pipeline in `pass` (colour `format`) and the copy are made.
    // A changed target needs the device idle, as remaking a swapchain does.
    bool prepare(VkRenderPass pass, VkFormat format, VkExtent2D size);
    // Outside a render pass: takes `target`, in `layout` before and after.
    void capture(VkCommandBuffer command, VkImage target, VkImageLayout layout);
    // Inside `pass`, on the target captured.
    void draw(VkCommandBuffer command, VkDescriptorSet post, const scene::DisplayOutput &display) const;
    uint64_t memoryBytes() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
