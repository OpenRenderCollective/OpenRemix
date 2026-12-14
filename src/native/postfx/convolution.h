#pragma once
#include "postfx/options.h"
#include <memory>
#include <string>
#include <vulkan/vulkan.h>

namespace remix::postfx {
  // What ConvolutionOptions::skyMask leaves out: the frame's sky (where the
  // camera ray missed) outside the sun's disc. From the renderer that drew it.
  struct SkyMask {
    VkImageView depth{}; // linear view depth, from 1e9 where the camera ray missed; null: no mask
    VkExtent2D guides{}; // depth's size (the frame's, or the render size under an upscaler)
    // The camera-relative inverse view-projection (column-major): NDC to
    // points relative to the eye.
    float inverseCamera[16]{};
    float sun[3]{};        // toward the sun
    float sunDiameter = 0; // degrees
  };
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
                const ConvolutionOptions &options, bool changed, const SkyMask &sky = {});
    // The spread frame: RGBA16F, general layout; the display at its origin.
    // (n/2 + 2) square: the display's region and a margin for the
    // composite's bicubic taps (n square with wholeGrid). Null until a record
    // succeeded.
    VkImageView output() const;
    VkImage outputImage() const;
    VkExtent2D outputSize() const;
    // Tests: every row and column of the n x n grid kept (the light spread
    // past the display's region too), not only the display's.
    void wholeGrid(bool whole);
    // The sky mask at the frame's size (R32F: 1 spreads, 0 masked), when the
    // last record applied one; null otherwise.
    VkImageView mask() const;
    // The display's extent on output(), its UV scale (composite.glsl).
    float uvScale(int axis) const;
    uint64_t memoryBytes() const;
    // The grid's size of the last record (quality 2 falls back to 1024 on a
    // device without 32 KiB of shared memory).
    uint32_t gridSize() const;
    // A kernel image that could not be read, or a device without the shared
    // memory; empty otherwise.
    const std::string &failure() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
