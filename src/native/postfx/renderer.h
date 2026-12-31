#pragma once
#include "postfx/convolution.h"
#include "postfx/options.h"
#include "scene/temporal.h"
#include "upscale/renderer.h"
#include <memory>
#include <string>

namespace remix::postfx {
  class State;
  enum class MeterMode { MaterialNormalized, SceneRadiance };
  struct MeterInputs {
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_GENERAL;
    // SceneRadiance adds this optional linear reflection image to unpremultiplied
    // HDR color. MaterialNormalized uses the renderer's own albedo guide instead.
    VkDescriptorImageInfo auxiliary{};
    // Optional scene-linear dome behind uncovered raster samples. Its constants
    // use the compositor's inverseProjection/viewToDome/radiance/target layout.
    VkDescriptorImageInfo background{};
    VkDescriptorBufferInfo backgroundConstants{};
    // Optional resolved linear material color for raster scene metering. Supplying
    // this selects the same material-normalized policy as the path tracer.
    VkDescriptorImageInfo material{};
    // Optional: the sky the convolution bloom's sky mask leaves out
    // (ConvolutionOptions::skyMask). The path tracer's, with the NUMOS sky.
    SkyMask sky;
    // The luminance in cd/m2 of one unit of colour, 0 where it is not known:
    // what tells the meter night from day (meter.h).
    float candelas = 0;
  };
  struct Statistics {
    float exposure = 1, target = 1, limit = 0, milliseconds = 0;
    uint64_t memoryBytes = 0, meterFrames = 0, bloomFrames = 0;
    bool adapting = false;
    std::string convolutionFailure; // Convolution::failure
  };
  // Shared by both compositors. The device cache owns the immutable layout.
  VkDescriptorSetLayout compositeLayout(VkDevice device);
  class Renderer {
  public:
    Renderer();
    ~Renderer();
    // Called only on the preparation worker. State survives target replacement.
    void initialize(VkPhysicalDevice physical, VkDevice device, uint32_t family, VkExtent2D display, VkExtent2D render,
                    bool meter, bool bloom, std::shared_ptr<State> state = {},
                    MeterMode mode = MeterMode::MaterialNormalized);
    std::shared_ptr<State> state() const;
    bool supports(VkExtent2D display, VkExtent2D render, bool meter, bool bloom) const;
    void selectFrame(uint32_t slot);
    void begin(VkCommandBuffer command);
    VkImageView materialGuide() const;
    upscale::Input materialInput() const;
    upscale::Input bloomOutput() const;
    bool needsGuide() const;
    void record(VkCommandBuffer command, upscale::Input hdr, const Options &options, scene::TemporalEpoch epoch,
                bool changed, bool bypass, float seconds = -1, uint64_t generation = 0, MeterInputs inputs = {});
    void freeze();
    VkDescriptorSet bindings() const;
    Statistics statistics() const;

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
  };
} // namespace remix::postfx
