#pragma once
// Stereo (OpenXR) cameras from one traced view (runtime/xr_session.h).
//
// The world camera is traced once, as a center ("cyclops") view whose
// projection covers both eyes' fields of view. Each eye is then resolved from
// that image by reprojection (upscale/shaders/xr_eye.frag). This file is the
// CPU-only math: the head pose composed onto the host's camera (head look), the
// eyes' cameras relative to it, and the center projection that covers them.
//
// Tracking poses are OpenXR's: right-handed, +x right, +y up, -z forward, in
// meters. The host's view space is whatever its projection implies: w = s z
// (s = +1: D3D style, +z forward; s = -1: OpenGL style, -z forward), +x right,
// +y up. Poses are converted by flipping z when s = +1 and scaling meters to
// the host's units.
#include "scene/types.h"

#include <array>

namespace remix::scene {
  struct StereoPose {
    std::array<float, 3> position{0, 0, 0};
    std::array<float, 4> orientation{0, 0, 0, 1}; // x, y, z, w
  };
  // OpenXR XrFovf: angles in radians, left and down negative.
  struct StereoFov {
    float left = -0.8f, right = 0.8f, up = 0.8f, down = -0.8f;
  };
  struct StereoInput {
    bool active = false;
    // Compose the head pose (relative to `reference`) onto the host's camera.
    // Off when a driver (GMXR) already places the host's camera at the head.
    bool headLook = false;
    float unitsPerMeter = 39.37f;
    // Added to each side of the union's horizontal tangents: what an eye sees
    // beside a near object that the center view does not.
    float parallaxMargin = 0.08f;
    // Each eye rendered on its own (Forward+): the world camera is an eye's,
    // not the center view covering both.
    bool separateEyes = false;
    StereoPose reference; // recentre pose (head look), tracking space
    StereoPose head;      // tracking space
    std::array<StereoPose, 2> eyes;
    std::array<StereoFov, 2> fov;
  };
  // Tangent extents of a view frustum: x right, y up, at unit forward distance.
  struct StereoTangents {
    float left = -1, right = 1, up = 1, down = -1;
  };
  struct StereoCameras {
    bool valid = false;
    // Clip from world of each eye, with the host's depth terms and Vulkan's
    // framebuffer Y (as NativeResources::camera()).
    std::array<Matrix, 2> eyeCameras{};
    std::array<std::array<float, 3>, 2> eyePositions{};
    // Each eye's world -> view and projection (without the Vulkan Y flip),
    // and its tangents: for a renderer that draws each eye on its own.
    std::array<Matrix, 2> eyeViews{}, eyeProjections{};
    std::array<StereoTangents, 2> eyeTangents{};
    StereoTangents center;
  };

  // Rotation (3 x 3 in a Matrix) and translation of a pose, as a rigid
  // transform in the host's view convention (`forwardSign` s, `unitsPerMeter`).
  Matrix stereoPoseMatrix(const StereoPose &pose, float forwardSign, float unitsPerMeter);
  // The relative transform a -> b: inverse(a) * b.
  StereoPose stereoRelative(const StereoPose &a, const StereoPose &b);
  // The yaw-only part of a pose (rotation about tracking +y) with its position:
  // head look recentres on where the user faces, not how their head is tilted.
  StereoPose stereoYawOnly(const StereoPose &pose);
  // The tangents covering both eyes as seen from the head, plus the margin.
  StereoTangents stereoUnion(const StereoInput &input, float forwardSign);
  // An off-axis projection with the given tangents and the depth terms (z and
  // w rows) of `depthFrom`, without the Vulkan Y flip.
  Matrix stereoProjection(const StereoTangents &tangents, const Matrix &depthFrom);
  // The host's view forward sign: +1 if its projection's w = +z.
  inline float stereoForwardSign(const Matrix &projection) { return projection[11] < 0 ? -1.f : 1.f; }

  struct StereoComposition {
    Matrix centerView{};       // world -> view of the traced center camera
    Matrix centerProjection{}; // without the Vulkan Y flip
    Matrix headDelta{};        // the head look's view-space transform (identity without it)
    StereoCameras cameras;
  };
  // The center camera and the eyes from the host's view and projection
  // (without the Vulkan Y flip). Pure: the same inputs give the same result,
  // so it can be applied again to a camera the host did not resubmit.
  StereoComposition stereoCompose(const StereoInput &input, const Matrix &hostView, const Matrix &hostProjection);
  // Matrix with Vulkan's framebuffer Y (negated second row).
  Matrix stereoFlipY(Matrix m);
} // namespace remix::scene
