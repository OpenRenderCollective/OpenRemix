#pragma once
#include "postfx/options.h"
#include <memory>
#include <string>
#include <vulkan/vulkan.h>

namespace remix::postfx {
  // Lens flares (shaders/lens_flare.comp): the frame's bright lights traced
  // through a real lens's surfaces (postfx/lens.h), and the ghosts their inner
  // reflections leave drawn into an image of their own, which the composite
  // adds. The starburst around a light is the convolution bloom's.
  class LensFlare {
  public:
    LensFlare(VkPhysicalDevice physical, VkDevice device);
    ~LensFlare();
    struct Frame {
      VkImageView view{};
      VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
      VkExtent2D display{};
      // The exposure state's buffer (its first float), used if `automatic`,
      // times the manual exposure: the threshold is after exposure.
      VkBuffer exposureState{};
      bool automatic = false;
      float exposure = 1;
      float seconds = -1; // since the last frame; negative: by the clock
      bool reset = false; // the view or world changed: lights do not fade across it
    };
    // Flares `frame` when `changed` or the settings did; `slot`: the
    // submission slot (gpuFrameCount). False while the lens or the pipelines
    // are being made, or after a failure: output() is not ready then.
    bool record(VkCommandBuffer command, uint32_t slot, const Frame &frame, const LensFlareOptions &options,
                bool changed);
    // The ghosts: RGBA16F, general layout, the whole display.
    VkImageView output() const;
    VkImage outputImage() const;
    VkExtent2D outputSize() const;
    uint64_t memoryBytes() const;
    // A prescription that could not be read (the built-in lens is used), or
    // why there are no flares; empty otherwise.
    const std::string &failure() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
