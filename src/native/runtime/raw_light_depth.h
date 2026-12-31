#pragma once
#include <remix/remix_raw_light_ext.h>

#include <cmath>

namespace remix::raw {
  // A perspective projection's depth is affine in 1 / w, w the distance along
  // the view direction: depth = a + b / w.
  struct DepthTerms {
    float a = 0, b = 0;
  };
  // Of a projection or view-projection, 16 floats with the clip z in elements
  // 2, 6, 10, 14 and the clip w in 3, 7, 11, 15 (scene::Matrix, and Direct3D's
  // m[row][column]). False: not a perspective projection.
  inline bool depthTerms(const float *m, DepthTerms &out) {
    const double ww = double(m[3]) * m[3] + double(m[7]) * m[7] + double(m[11]) * m[11];
    if (!(ww > 1e-20))
      return false;
    const double a = (double(m[2]) * m[3] + double(m[6]) * m[7] + double(m[10]) * m[11]) / ww;
    out = {float(a), float(m[14] - a * m[15])};
    return std::isfinite(out.a) && std::isfinite(out.b) && out.b != 0;
  }

  // How the shader writes the host's depth.
  struct DepthTarget {
    DepthTerms terms;
    bool viewDistance = false; // w itself, not a + b / w
    float miss = 1;            // where nothing was hit
  };
  // Null when it can be used, else why not.
  inline const char *depthTarget(const remixapi_RawLightDepthEXT &depth, DepthTarget &out) {
    out = {};
    switch (depth.type) {
    case REMIXAPI_RAW_LIGHT_DEPTH_PLANES_EXT: {
      const double n = depth.nearPlane, f = depth.farPlane;
      if (!(n > 0) || !std::isfinite(n) || !(f >= 0) || (std::isfinite(f) && f > 0 && f <= n))
        return "the near plane must be above 0 and the far plane beyond it (or 0: infinite)";
      const bool infinite = f == 0 || !std::isfinite(f);
      if (depth.reversed)
        out.terms = infinite ? DepthTerms{0, float(n)} : DepthTerms{float(-n / (f - n)), float(n * f / (f - n))};
      else
        out.terms = infinite ? DepthTerms{1, float(-n)} : DepthTerms{float(f / (f - n)), float(-n * f / (f - n))};
      out.miss = depth.reversed ? 0.f : 1.f;
      return nullptr;
    }
    case REMIXAPI_RAW_LIGHT_DEPTH_PROJECTION_EXT:
      if (!depthTerms(&depth.projection[0][0], out.terms))
        return "the depth projection is not a perspective projection";
      out.miss = depth.reversed ? 0.f : 1.f;
      return nullptr;
    case REMIXAPI_RAW_LIGHT_DEPTH_VIEW_DISTANCE_EXT:
      if (!(depth.farPlane > 0) || !std::isfinite(depth.farPlane))
        return "view distance needs a far plane, the value where nothing was hit";
      out.viewDistance = true;
      out.miss = depth.farPlane;
      return nullptr;
    default:
      return "unknown depth type";
    }
  }
} // namespace remix::raw
