#pragma once
#include <array>
#include <cstdint>

namespace remix::scene {
  // RTX Remix's material blend types (AperturePBR_Opacity blend_type, the
  // BlendType of remixapi_MaterialInfoOpaqueEXT::blendType_value) as the colour
  // blend factors (VkBlendFactor) of the draw call each stands for: the inverse
  // of dxvk-remix's translation from a draw call's blend state
  // (rtx_instance_manager.cpp). Inverted swaps the source term for its
  // complement. The emissive and plain variants of a reverse mode share their
  // factors: the path tracer takes an additive layer as light either way.
  //   0 Alpha                 SRC_ALPHA, ONE_MINUS_SRC_ALPHA
  //   1 Alpha Emissive        SRC_ALPHA, ONE
  //   2 Reverse Alpha Emiss.  ONE, SRC_ALPHA
  //   3 Color                 SRC_COLOR, ONE_MINUS_SRC_COLOR
  //   4 Color Emissive        SRC_COLOR, ONE
  //   5 Reverse Color Emiss.  ONE, SRC_COLOR
  //   6 Emissive              ONE, ONE
  //   7 Multiplicative        DST_COLOR, ZERO
  //   8 Double Multiplicative DST_COLOR, SRC_COLOR
  //   9 Reverse Alpha         ONE, SRC_ALPHA
  //  10 Reverse Color         ONE, SRC_COLOR
  // Returns {src, dst}; a type outside 0-10 is plain alpha.
  inline std::array<uint32_t, 2> blendTypeFactors(uint32_t type, bool inverted) {
    constexpr uint32_t zero = 0, one = 1, srcColor = 2, oneMinusSrcColor = 3, dstColor = 4, srcAlpha = 6,
                       oneMinusSrcAlpha = 7;
    switch (type) {
    case 1:
      return {inverted ? oneMinusSrcAlpha : srcAlpha, one};
    case 2:
    case 9:
      return {one, inverted ? oneMinusSrcAlpha : srcAlpha};
    case 3:
      return inverted ? std::array<uint32_t, 2>{oneMinusSrcColor, srcColor}
                      : std::array<uint32_t, 2>{srcColor, oneMinusSrcColor};
    case 4:
      return {inverted ? oneMinusSrcColor : srcColor, one};
    case 5:
    case 10:
      return {one, inverted ? oneMinusSrcColor : srcColor};
    case 6:
      return {one, one};
    case 7:
      return {dstColor, zero};
    case 8:
      return {dstColor, srcColor};
    default:
      return inverted ? std::array<uint32_t, 2>{oneMinusSrcAlpha, srcAlpha}
                      : std::array<uint32_t, 2>{srcAlpha, oneMinusSrcAlpha};
    }
  }
} // namespace remix::scene
