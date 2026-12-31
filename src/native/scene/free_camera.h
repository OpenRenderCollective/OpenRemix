#pragma once
#include "scene/free_camera_math.h"
#include <array>

namespace remix::scene {
  // What the free camera (ui/free_camera.h) shows this frame, for
  // NativeResources::applyFreeCamera.
  struct FreeCameraView {
    bool active = false;
    // The view jumped, so earlier frames' images are of no use.
    bool cut = false;
    // In the host's coordinates.
    free_camera::Matrix4d viewToWorld;
    // For the x and y rows of the host's projection: the camera's own lens.
    double projectionScale = 1;
    // The first-person weapon and hands are left out.
    bool hideViewModel = false;
  };

  inline free_camera::Matrix4d widen(const std::array<float, 16> &m) {
    free_camera::Matrix4d result;
    for (int i = 0; i < 16; ++i)
      result[i / 4][i % 4] = m[i];
    return result;
  }
} // namespace remix::scene
