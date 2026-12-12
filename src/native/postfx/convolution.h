#pragma once
#include "postfx/options.h"
#include <memory>
#include <string>
#include <vulkan/vulkan.h>

namespace remix::postfx {
  // Convolution bloom (shaders/convolution.comp): the linear HDR frame
  // convolved, by FFT, with the diffraction pattern of a camera aperture
  // (glare, starbursts, their spectral fringes), alongside the pyramid bloom.
  // The kernel is normalized, so the composite moves light into the glare
  // rather than adding it (shaders/glare.glsl).
  class Convolution {
  public:
    Convolution(VkPhysicalDevice physical, VkDevice device);
    ~Convolution();
    // Spreads `frame` (display size, `layout`) when `changed` or the kernel's
    // settings changed; `slot`: the submission slot (gpuFrameCount). False
    // while the pipelines compile, or after a failure: output() is not
    // ready then.
    bool record(VkCommandBuffer command, uint32_t slot, VkImageView frame, VkImageLayout layout, VkExtent2D display,
                const ConvolutionOptions &options, bool changed);
    // The spread frame: RGBA16F, n x n, general layout; the display at its
    // origin. Null until a record succeeded.
    VkImageView output() const;
    VkImage outputImage() const;
    // The display's extent on output(), its UV scale (composite.glsl).
    float uvScale(int axis) const;
    uint64_t memoryBytes() const;
    // A kernel image that could not be read, or a device without the shared
    // memory; empty otherwise.
    const std::string &failure() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
