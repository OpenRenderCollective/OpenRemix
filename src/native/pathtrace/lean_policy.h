#pragma once
#include <algorithm>
#include <cstdint>

namespace remix::trace {
  // What the lighting stages compile out because the scene has none of it
  // (Gpu::leanLighting), from what the frames' scenes show. A choice is a
  // variant of every lighting stage, minutes of compiling: 41 s for one stage
  // on an RTX 5080 when a scene got its first displaced material in play.
  struct LeanPolicy {
    enum Mode : uint32_t {
      Never = 0,     // the stages as the settings compile them, for any scene
      Once = 1,      // one choice, when the scene has settled; a feature that comes later goes back to those stages
      EveryScene = 2 // each frame's own scene, as before
    };
    // Frames in a row without a new feature before the choice: a scene that
    // streams in gets its height maps seconds after its first picture.
    static constexpr uint32_t settleFrames = 600;
    uint32_t seen = 0;    // features any scene had
    uint32_t settled = 0; // frames since the last new one
    uint32_t chosen = 0;
    bool decided = false;

    // absent: the features (of `all`) this frame's scene does not have, those
    // turned off by a setting (`off`) included. cheap: features that alone are
    // not worth a set of variants (Once): left out only along with another.
    // Returns the features to compile out.
    uint32_t update(uint32_t absent, uint32_t off, uint32_t cheap, uint32_t all, uint32_t mode) {
      if (mode == EveryScene)
        return absent;
      if (mode == Never)
        return off;
      const uint32_t present = all & ~absent;
      if (present & ~seen) {
        seen |= present;
        settled = 0;
      } else
        settled = std::min(settled + 1, settleFrames);
      if (!decided && settled == settleFrames) {
        decided = true;
        const uint32_t out = all & ~seen;
        chosen = out & ~cheap & ~off ? out : 0;
      }
      if (chosen & present)
        chosen = 0; // for good: the next choice would compile in play
      return chosen | off;
    }
  };
} // namespace remix::trace
