#pragma once
#include "scene/types.h"
#include <cmath>
#include <cstdint>

namespace remix::scene {
  // The world's up axis for rtx.native.pathtrace.volumetricUpAxis Auto (3):
  // game cameras do not roll, so their right axis stays level whichever way
  // they look, and the axis it leaves is up. Facing along an axis it tells
  // nothing: how the camera's own up axis leans then counts, but only until its
  // right axis has told once, as looking steeply down it leans the wrong way
  // (the sun would turn over). Averaged over about a second; only a clear
  // difference moves the result (1 Y, 2 Z).
  class UpAxisDetector {
  public:
    void observe(const Matrix &viewToWorld) {
      const float right = std::hypot(viewToWorld[0], viewToWorld[1], viewToWorld[2]),
                  up = std::hypot(viewToWorld[4], viewToWorld[5], viewToWorld[6]);
      if (!(right > 1e-6f && up > 1e-6f))
        return;
      const float y = std::abs(viewToWorld[1]) / right, z = std::abs(viewToWorld[2]) / right;
      const bool tells = std::hypot(y, z) > .1f;
      if (!tells && m_told)
        return;
      m_told |= tells;
      // Above 0: up is Z.
      const float score = tells ? y - z : (std::abs(viewToWorld[6]) - std::abs(viewToWorld[5])) / up;
      m_score += (score - m_score) * .02f;
      if (m_axis == 2 && m_score < -.1f)
        m_axis = 1;
      else if (m_axis == 1 && m_score > .1f)
        m_axis = 2;
    }
    // A setting's axis: itself, or the detected one for Auto.
    uint32_t resolve(uint32_t setting) const { return setting > 2 ? m_axis : setting; }

  private:
    float m_score = 0;
    bool m_told = false; // the right axis has
    uint32_t m_axis = 2;
  };
} // namespace remix::scene
