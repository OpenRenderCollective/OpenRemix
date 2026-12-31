#include "postfx/remixfx_frame.h"
#include <algorithm>
#include <cmath>

namespace remix::postfx::remixfx {
  namespace {
    using scene::inverse;
    using scene::Matrix;
    using scene::multiply;

    struct View {
      Matrix view, viewInverse, projection, jittered, translated;
    };
    View converted(Matrix view, Matrix projection, const float jitter[2], const uint32_t size[2]) {
      // A view that looks along -z has w = -z.
      if (projection[11] < 0)
        for (int i = 0; i < 4; ++i) {
          view[i * 4 + 2] = -view[i * 4 + 2];
          projection[8 + i] = -projection[8 + i];
        }
      for (int column = 0; column < 4; ++column)
        projection[column * 4 + 1] = -projection[column * 4 + 1];
      // The traced ray of a pixel leaves `jitter` beside its centre, so what
      // it sees is drawn that much the other way.
      const float x = -2 * jitter[0] / float(size[0]), y = 2 * jitter[1] / float(size[1]);
      Matrix jittered = projection;
      for (int column = 0; column < 4; ++column) {
        jittered[column * 4] += x * projection[column * 4 + 3];
        jittered[column * 4 + 1] += y * projection[column * 4 + 3];
      }
      Matrix translated = view;
      translated[12] = translated[13] = translated[14] = 0;
      return {view, inverse(view), projection, jittered, translated};
    }
    // The nearer of the distances that depth 0 and depth 1 stand for.
    float nearPlane(const Matrix &projection) {
      const float w = projection[11], a = projection[10], b = projection[14];
      float nearest = 0;
      for (const float distance : {-b / a, b / (w - a)})
        if (std::isfinite(distance) && distance > 0 && (nearest == 0 || distance < nearest))
          nearest = distance;
      return nearest;
    }
  } // namespace

  bool fillCamera(FrameData &data, const Camera &camera) {
    std::copy_n(camera.renderSize, 2, data.renderSize);
    for (int i = 0; i < 2; ++i)
      data.invRenderSize[i] = 1.f / float(std::max(camera.renderSize[i], 1u));
    data.cameraFlags = 0;
    const auto fill = [&](const Camera &from) {
      const uint32_t size[2] = {std::max(from.renderSize[0], 1u), std::max(from.renderSize[1], 1u)};
      const auto now = converted(from.view, from.projection, from.jitter, size);
      const auto before = converted(from.previousView, from.previousProjection, from.previousJitter, size);
      const Matrix projectionInverse = inverse(now.projection), jitteredInverse = inverse(now.jittered);
      data.worldToView = now.view;
      data.viewToWorld = now.viewInverse;
      data.viewToProjection = now.projection;
      data.projectionToView = projectionInverse;
      data.viewToProjectionJittered = now.jittered;
      data.projectionToViewJittered = jitteredInverse;
      data.worldToProjectionJittered = multiply(now.jittered, now.view);
      data.projectionToWorldJittered = multiply(now.viewInverse, jitteredInverse);
      data.translatedWorldToView = now.translated;
      data.translatedWorldToProjectionJittered = multiply(now.jittered, now.translated);
      data.projectionToTranslatedWorld = multiply(inverse(now.translated), projectionInverse);
      data.previousWorldToView = before.view;
      data.previousViewToWorld = before.viewInverse;
      data.previousWorldToProjection = multiply(before.projection, before.view);
      data.previousWorldToProjectionJittered = multiply(before.jittered, before.view);
      data.previousProjectionToView = inverse(before.projection);
      data.previousProjectionToViewJittered = inverse(before.jittered);
      data.previousTranslatedWorldToView = before.translated;
      data.previousTranslatedWorldToProjection = multiply(before.projection, before.translated);
      data.projectionToPreviousProjectionJittered =
          multiply(multiply(before.jittered, multiply(before.view, now.viewInverse)), jitteredInverse);
      data.nearPlane = nearPlane(now.projection);
    };
    try {
      fill(camera);
      return true;
    } catch (remixapi_ErrorCode) {
      Camera none;
      std::copy_n(camera.renderSize, 2, none.renderSize);
      fill(none);
      return false;
    }
  }
} // namespace remix::postfx::remixfx
