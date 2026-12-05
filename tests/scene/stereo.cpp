// Stereo cameras from one traced view (scene/stereo.h).
#include "scene/stereo.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace remix::scene;
namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approx(float a, float b, float tolerance = 1e-4f) { return std::abs(a - b) <= tolerance; }
  // A D3D-style host projection: w = +z, 90 degrees, near 1, far 1000.
  Matrix hostProjection() {
    Matrix m{};
    m[0] = 1, m[5] = 1;
    m[10] = 1000.f / 999.f, m[11] = 1, m[14] = -1000.f / 999.f;
    return m;
  }
  std::array<float, 4> apply(const Matrix &m, std::array<float, 4> v) {
    std::array<float, 4> r{};
    for (int row = 0; row < 4; ++row)
      for (int c = 0; c < 4; ++c)
        r[row] += m[c * 4 + row] * v[c];
    return r;
  }
  StereoInput twoEyes(float ipd) {
    StereoInput input;
    input.active = true;
    input.unitsPerMeter = 100; // centimetres
    input.parallaxMargin = 0;
    input.eyes[0].position = {-ipd / 2, 0, 0};
    input.eyes[1].position = {ipd / 2, 0, 0};
    input.fov[0] = {-0.9f, 0.7f, 0.8f, -0.8f};
    input.fov[1] = {-0.7f, 0.9f, 0.8f, -0.8f};
    return input;
  }
} // namespace

int main() {
  {
    // Converting a pose: OpenXR -z forward is the host's +z (w = +z).
    StereoPose pose;
    pose.position = {0.1f, 0.2f, -0.3f};
    const Matrix m = stereoPoseMatrix(pose, 1, 100);
    require(approx(m[12], 10) && approx(m[13], 20) && approx(m[14], 30),
            "pose translation: meters to units, z flipped");
    // 90 degrees about +y: OpenXR forward (-z) turns to -x (left).
    pose = {};
    pose.orientation = {0, std::sin(0.785398f), 0, std::cos(0.785398f)};
    const Matrix r = stereoPoseMatrix(pose, 1, 1);
    const auto forward = apply(r, {0, 0, 1, 0}); // host forward
    require(approx(forward[0], -1) && approx(forward[2], 0), "yaw left turns host forward to -x");
  }
  {
    // Relative pose and yaw-only recentring.
    StereoPose a, b;
    a.position = {1, 0, 0};
    a.orientation = {0, std::sin(0.5f), 0, std::cos(0.5f)};
    b = a;
    const auto rel = stereoRelative(a, b);
    require(approx(rel.position[0], 0) && approx(rel.orientation[3], 1), "a pose relative to itself is identity");
    StereoPose tilted;
    tilted.orientation = {std::sin(0.3f), 0, 0, std::cos(0.3f)}; // pitch only
    const auto yaw = stereoYawOnly(tilted);
    require(approx(yaw.orientation[1], 0) && approx(std::abs(yaw.orientation[3]), 1), "pitch is not recentred");
  }
  {
    // The union covers both eyes: left from the left eye, right from the right.
    const auto input = twoEyes(0.064f);
    const auto t = stereoUnion(input, 1);
    require(approx(t.left, std::tan(-0.9f)) && approx(t.right, std::tan(0.9f)), "union horizontal tangents");
    require(approx(t.up, std::tan(0.8f)) && approx(t.down, std::tan(-0.8f)), "union vertical tangents");
  }
  {
    // The center projection maps its tangents to the clip edges, depth kept.
    StereoTangents t{-1.5f, 0.5f, 1, -0.5f};
    const Matrix host = hostProjection();
    const Matrix p = stereoProjection(t, host);
    auto ndc = [&](float x, float y, float z) {
      const auto c = apply(p, {x, y, z, 1});
      return std::array<float, 3>{c[0] / c[3], c[1] / c[3], c[2] / c[3]};
    };
    const auto left = ndc(-1.5f * 10, 0, 10), right = ndc(0.5f * 10, 0, 10);
    require(approx(left[0], -1) && approx(right[0], 1), "x tangents at the clip edges");
    const auto up = ndc(0, 1 * 10, 10), down = ndc(0, -0.5f * 10, 10);
    require(approx(up[1], 1) && approx(down[1], -1), "y tangents at the clip edges");
    const auto hostDepth = apply(host, {0, 0, 10, 1});
    require(approx(ndc(0, 0, 10)[2], hostDepth[2] / hostDepth[3]), "depth is the host's");
  }
  {
    // Without head look the center is the host's camera; the eyes sit half the
    // IPD beside it in the host's units, and a point straight ahead of an eye
    // lands at its projection's own center.
    const auto input = twoEyes(0.064f);
    Matrix view = identity();
    view[14] = -50; // the host's camera at z = 50 (world), looking +z
    const auto c = stereoCompose(input, view, hostProjection());
    require(c.cameras.valid, "composed");
    require(approx(c.centerView[14], -50), "center view is the host's");
    require(approx(c.cameras.eyePositions[0][0], -3.2f) && approx(c.cameras.eyePositions[1][0], 3.2f),
            "eyes half the IPD aside in units");
    require(approx(c.cameras.eyePositions[0][2], 50), "eyes at the host's camera depth");
    // Right eye, a point straight ahead of it: its own (asymmetric) center.
    const auto clip = apply(c.cameras.eyeCameras[1], {3.2f, 0, 150, 1});
    const float centerX = (std::tan(-0.7f) + std::tan(0.9f)) / 2 / ((std::tan(0.9f) - std::tan(-0.7f)) / 2);
    require(approx(clip[0] / clip[3], -centerX, 1e-3f), "eye projection is off-axis");
    require(approx(clip[1] / clip[3], 0, 1e-3f), "straight ahead is vertically centred (Y flipped)");
  }
  {
    // Head look: the head turned 90 degrees left, recentred facing forward:
    // the center camera looks along the host's -x.
    auto input = twoEyes(0);
    input.headLook = true;
    input.head.orientation = {0, std::sin(0.785398f), 0, std::cos(0.785398f)};
    for (auto &eye : input.eyes)
      eye.orientation = input.head.orientation;
    const auto c = stereoCompose(input, identity(), hostProjection());
    const Matrix toWorld = inverse(c.centerView);
    const auto forward = apply(toWorld, {0, 0, 1, 0});
    require(approx(forward[0], -1) && approx(forward[2], 0), "head look turns the camera");
    // Applying again to the same host camera gives the same result.
    const auto again = stereoCompose(input, identity(), hostProjection());
    for (int i = 0; i < 16; ++i)
      require(approx(again.centerView[i], c.centerView[i]) && approx(again.centerProjection[i], c.centerProjection[i]),
              "composition is pure");
  }
  return 0;
}
