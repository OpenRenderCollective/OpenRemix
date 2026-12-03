#pragma once
#include <cstdint>

namespace remix::scene {
  // What the display is sent (displayColor in pathtrace/shaders/display.glsl):
  // SDR, or HDR10 with its peak and paper white nits (runtime/hdr_output.h);
  // prism tonemapped, or clipped (rtx.native.pathtrace.prism off); prism's
  // curve in OpenRemix's primaries, or BT.709 (rtx.native.pathtrace.prismPrimaries).
  struct DisplayOutput {
    bool hdr10 = false;
    float peakNits = 1000, paperWhiteNits = 203;
    bool prism = true, prismBt709 = false;
    // displayColor's `display`: bit 0 HDR10, bit 2 no prism, bit 3 prism in BT.709.
    uint32_t mode() const { return (hdr10 ? 1u : 0u) | (prism ? 0u : 4u) | (prismBt709 ? 8u : 0u); }
  };
} // namespace remix::scene
