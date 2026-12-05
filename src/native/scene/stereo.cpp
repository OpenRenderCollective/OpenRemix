#include "scene/stereo.h"

#include <algorithm>
#include <cmath>

namespace remix::scene {
  namespace {
    using Quat = std::array<float, 4>;
    using Vec3 = std::array<float, 3>;

    Quat conjugate(const Quat &q) { return {-q[0], -q[1], -q[2], q[3]}; }
    Quat multiply(const Quat &a, const Quat &b) {
      return {
          a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
          a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    }
    Quat normalized(Quat q) {
      const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
      if (!(n > 1e-8f))
        return {0, 0, 0, 1};
      for (float &v : q)
        v /= n;
      return q;
    }
    Vec3 rotate(const Quat &q, const Vec3 &v) {
      const Quat p{v[0], v[1], v[2], 0};
      const Quat r = multiply(multiply(q, p), conjugate(q));
      return {r[0], r[1], r[2]};
    }
    // Column-major rotation of a unit quaternion.
    void rotation(const Quat &q, float m[3][3]) { // m[column][row]
      const float x = q[0], y = q[1], z = q[2], w = q[3];
      m[0][0] = 1 - 2 * (y * y + z * z), m[0][1] = 2 * (x * y + z * w), m[0][2] = 2 * (x * z - y * w);
      m[1][0] = 2 * (x * y - z * w), m[1][1] = 1 - 2 * (x * x + z * z), m[1][2] = 2 * (y * z + x * w);
      m[2][0] = 2 * (x * z + y * w), m[2][1] = 2 * (y * z - x * w), m[2][2] = 1 - 2 * (x * x + y * y);
    }
  } // namespace

  Matrix stereoFlipY(Matrix m) {
    for (int c = 0; c < 4; ++c)
      m[c * 4 + 1] = -m[c * 4 + 1];
    return m;
  }

  Matrix stereoPoseMatrix(const StereoPose &pose, float forwardSign, float unitsPerMeter) {
    // S R S and S t: S = diag(1, 1, -s) maps OpenXR's -z forward to the host's.
    const float flip[3] = {1, 1, -forwardSign};
    float r[3][3];
    rotation(normalized(pose.orientation), r);
    Matrix m = identity();
    for (int c = 0; c < 3; ++c)
      for (int row = 0; row < 3; ++row)
        m[c * 4 + row] = flip[row] * r[c][row] * flip[c];
    for (int row = 0; row < 3; ++row)
      m[12 + row] = flip[row] * pose.position[row] * unitsPerMeter;
    return m;
  }

  StereoPose stereoRelative(const StereoPose &a, const StereoPose &b) {
    const Quat inverse = conjugate(normalized(a.orientation));
    const Vec3 offset{b.position[0] - a.position[0], b.position[1] - a.position[1], b.position[2] - a.position[2]};
    StereoPose result;
    result.position = rotate(inverse, offset);
    result.orientation = normalized(multiply(inverse, normalized(b.orientation)));
    return result;
  }

  StereoPose stereoYawOnly(const StereoPose &pose) {
    // The heading of the pose's forward (-z) projected on the horizontal plane.
    const Vec3 forward = rotate(normalized(pose.orientation), {0, 0, -1});
    const float yaw = std::atan2(-forward[0], -forward[2]); // about +y, 0 facing -z
    StereoPose result;
    result.position = pose.position;
    result.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
    return result;
  }

  StereoTangents stereoUnion(const StereoInput &input, float) {
    StereoTangents t{1e9f, -1e9f, -1e9f, 1e9f};
    for (int eye = 0; eye < 2; ++eye) {
      // The eye's frustum corners (OpenXR: -z forward), seen from the head.
      const auto relative = stereoRelative(input.head, input.eyes[eye]);
      const auto &f = input.fov[eye];
      const float xs[2] = {std::tan(f.left), std::tan(f.right)}, ys[2] = {std::tan(f.down), std::tan(f.up)};
      for (float x : xs)
        for (float y : ys) {
          const Vec3 d = rotate(normalized(relative.orientation), {x, y, -1});
          const float depth = std::max(-d[2], 1e-3f);
          t.left = std::min(t.left, d[0] / depth);
          t.right = std::max(t.right, d[0] / depth);
          t.down = std::min(t.down, d[1] / depth);
          t.up = std::max(t.up, d[1] / depth);
        }
    }
    t.left -= input.parallaxMargin;
    t.right += input.parallaxMargin;
    return t;
  }

  Matrix stereoProjection(const StereoTangents &t, const Matrix &depthFrom) {
    const float s = stereoForwardSign(depthFrom);
    const float halfX = (t.right - t.left) / 2, centerX = (t.right + t.left) / 2;
    const float halfY = (t.up - t.down) / 2, centerY = (t.up + t.down) / 2;
    Matrix m{};
    m[0] = 1 / halfX;
    m[8] = -s * centerX / halfX;
    m[5] = 1 / halfY;
    m[9] = -s * centerY / halfY;
    for (int c = 0; c < 4; ++c) {
      m[c * 4 + 2] = depthFrom[c * 4 + 2];
      m[c * 4 + 3] = depthFrom[c * 4 + 3];
    }
    return m;
  }

  StereoComposition stereoCompose(const StereoInput &input, const Matrix &hostView, const Matrix &hostProjection) {
    StereoComposition result;
    const float s = stereoForwardSign(hostProjection);
    const float units = input.unitsPerMeter;
    result.headDelta = input.headLook
                           ? stereoPoseMatrix(stereoRelative(stereoYawOnly(input.reference), input.head), s, units)
                           : identity();
    const Matrix centerToWorld = multiply(inverse(hostView), result.headDelta);
    result.centerView = inverse(centerToWorld);
    result.cameras.center = stereoUnion(input, s);
    result.centerProjection = stereoProjection(result.cameras.center, hostProjection);
    for (int eye = 0; eye < 2; ++eye) {
      const Matrix eyeToWorld =
          multiply(centerToWorld, stereoPoseMatrix(stereoRelative(input.head, input.eyes[eye]), s, units));
      const auto &f = input.fov[eye];
      const StereoTangents tangents{std::tan(f.left), std::tan(f.right), std::tan(f.up), std::tan(f.down)};
      const Matrix projection = stereoProjection(tangents, hostProjection);
      result.cameras.eyeViews[eye] = inverse(eyeToWorld);
      result.cameras.eyeProjections[eye] = projection;
      result.cameras.eyeTangents[eye] = tangents;
      result.cameras.eyeCameras[eye] = stereoFlipY(multiply(projection, inverse(eyeToWorld)));
      result.cameras.eyePositions[eye] = {eyeToWorld[12], eyeToWorld[13], eyeToWorld[14]};
    }
    result.cameras.valid = true;
    return result;
  }
} // namespace remix::scene
