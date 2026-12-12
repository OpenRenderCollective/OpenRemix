#pragma once
#include "upscale/renderer.h"
#include <memory>

namespace remix::postfx {
  // Motion blur: a reconstruction filter over the finished linear HDR frame,
  // along the frame's motion vectors (shaders/motion_blur.comp), written back
  // into that frame before exposure, bloom and the display composite read it.
  struct MotionBlurOptions {
    // The exposure as a fraction of the frame's interval: a surface is drawn
    // out over this much of its motion since the previous frame.
    float shutter = .5f;
    // Taps to each side at most (one per two pixels of blur, three at least).
    uint32_t samples = 12;
    // Only what the frame's mask marks blurs (a view model); the rest is still.
    bool maskedOnly = false;
  };
  struct MotionBlurInputs {
    // The frame: read, then overwritten. General layout.
    upscale::Input color;
    VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT; // or VK_FORMAT_R32G32B32A32_SFLOAT
    VkExtent2D display{};
    // At the guides' size, general layout: motion (xy: pixels to the previous
    // frame's position, w > 0 where valid), view depth, and the mask (a: 1 on
    // what maskedOnly blurs).
    upscale::Input motion, depth, mask;
    VkExtent2D guides{};
    uint32_t frame = 0; // any counter: the taps' noise
  };
  class MotionBlur {
  public:
    MotionBlur(VkPhysicalDevice physical, VkDevice device);
    ~MotionBlur();
    // Blurs the frame in place. `slot`: the submission slot (gpuFrameCount).
    // False while the pipelines are still compiling (the frame is left as it
    // is), or after a failure.
    bool record(VkCommandBuffer command, uint32_t slot, const MotionBlurInputs &inputs,
                const MotionBlurOptions &options);
    uint64_t memoryBytes() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
