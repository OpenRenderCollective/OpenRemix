#pragma once

#include <algorithm>
#include <cstdint>

// The path tracer's texture table (scene.glsl `textures`): how many slots a
// device gets and how the frame shares them out.
namespace remix::trace {
  // Every device that traces has the minimum (runtime/device.cpp). The maximum
  // is what the frame's sRGB bits hold (Frame::srgbTextures).
  constexpr uint32_t minimumTextureSlots = 4096, maximumTextureSlots = 16384;
  // Left free by the scene's materials: the stand-in of what does not fit, the
  // dome or sky, the cloud shadow, light cookies, cut coverage and, in the
  // last slot, the host's paint.
  constexpr uint32_t reservedTextureSlots = 64;
  // Other descriptors a stage sees beside the table (the denoisers' sets).
  constexpr uint32_t otherStageResources = 512;

  // descriptors: the lowest of the device's per-stage and per-set limits for
  // samplers and sampled images; resources: its maxPerStageResources.
  constexpr uint32_t textureSlots(uint32_t descriptors, uint32_t resources) {
    const uint32_t beside = resources > otherStageResources ? resources - otherStageResources : 0;
    return std::clamp(std::min(descriptors, beside), minimumTextureSlots, maximumTextureSlots);
  }
} // namespace remix::trace
