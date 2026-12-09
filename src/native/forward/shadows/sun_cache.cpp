#include "forward/shadows/sun_cache.h"
#include <cmath>

namespace remix::forward::shadows {
  namespace {
    bool affine(const Matrix &matrix) {
      for (float value : matrix)
        if (!std::isfinite(value)) return false;
      return matrix[3] == 0 && matrix[7] == 0 && matrix[11] == 0 && matrix[15] == 1;
    }
    // A static cascade is rendered over a box `margin` larger than the fit
    // (each side) and kept while each new fit lies inside it: the cascades
    // follow the camera, and a headset's eye is never still. Its texels are
    // 1/(1 + 2 margin) of the fit's; a fit much smaller than the rendered box
    // (a cascade that shrank) is redrawn rather than kept coarse.
    constexpr float margin = .075f, scale = 1 / (1 + 2 * margin);
    Matrix padded(const Matrix &fit) {
      auto result = fit;
      for (uint32_t column = 0; column < 4; ++column) {
        result[column * 4] *= scale;
        result[column * 4 + 1] *= scale;
        result[column * 4 + 2] *= scale;
      }
      result[14] += margin * scale;
      return result;
    }
    bool reuseProjection(const Matrix &rendered, const Matrix &requested, uint32_t resolution) {
      if (!resolution || !affine(rendered) || !affine(requested)) return false;
      Matrix inverse;
      try {
        inverse = scene::inverse(requested);
      } catch (remixapi_ErrorCode) {
        return false;
      }
      if (!affine(inverse)) return false;
      const auto previousClip = scene::multiply(rendered, inverse);
      if (!affine(previousClip)) return false;
      // The fit's clip box, in the rendered map's clip space: inside it (with
      // room for rounding), and not much smaller.
      // Fit noise of up to an eighth of a texel, as before the margin.
      const float slack = std::max(1e-5f, .125f / float(resolution));
      Vec3 low{1e30f, 1e30f, 1e30f}, high{-1e30f, -1e30f, -1e30f};
      for (uint32_t corner = 0; corner < 8; ++corner) {
        const Vec3 point{corner & 1 ? 1.f : -1.f, corner & 2 ? 1.f : -1.f,
                         corner & 4 ? 1.f : 0.f};
        const auto previous = transformPoint(previousClip, point);
        for (uint32_t axis = 0; axis < 3; ++axis) {
          if (!std::isfinite(previous[axis])) return false;
          low[axis] = std::min(low[axis], previous[axis]);
          high[axis] = std::max(high[axis], previous[axis]);
        }
      }
      for (uint32_t axis = 0; axis < 2; ++axis)
        if (low[axis] < -1 - slack || high[axis] > 1 + slack || high[axis] - low[axis] < 2 * scale * .9f)
          return false;
      return low[2] >= -slack && high[2] <= 1 + slack;
    }
  }
  std::array<bool, cascadeCount> SunCache::update(const std::shared_ptr<const scene::BakeScene> &source,
                                                 bool enabled, std::array<Matrix, cascadeCount> &matrices,
                                                 uint32_t resolution) {
    const bool reset = !m_initialized || m_enabled != enabled || m_hasSource != bool(source) ||
                       m_source.lock() != source || m_resolution != resolution;
    std::array<bool, cascadeCount> dirty;
    for (uint32_t c = 0; c < cascadeCount; ++c) {
      if (!reset && enabled && m_matrices[c] != matrices[c] &&
          reuseProjection(m_matrices[c], matrices[c], resolution)) matrices[c] = m_matrices[c];
      else if (enabled && (reset || m_matrices[c] != matrices[c])) matrices[c] = padded(matrices[c]);
      dirty[c] = reset || (enabled && m_matrices[c] != matrices[c]);
    }
    m_source = source;
    m_hasSource = bool(source);
    m_enabled = enabled;
    m_matrices = matrices;
    m_resolution = resolution;
    m_initialized = true;
    return dirty;
  }
}
