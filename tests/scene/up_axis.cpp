// The world's up axis from how a game's camera turns (scene/up_axis.h).
#include "scene/up_axis.h"

#include <cstdio>
#include <stdexcept>

using namespace remix;

namespace {
  void require(bool condition, const char *message) {
    if (!condition)
      throw std::runtime_error(message);
  }
  // A camera's axes in a world whose up is Z or Y: yaw about it, then pitch down, in degrees.
  scene::Matrix camera(float yaw, float pitch, bool zUp, float roll = 0) {
    const float a = yaw * .0174532925f, b = pitch * .0174532925f, c = roll * .0174532925f;
    const float right[3] = {std::sin(a), -std::cos(a), 0};
    const float up[3] = {std::cos(a) * std::sin(b), std::sin(a) * std::sin(b), std::cos(b)};
    auto m = scene::identity();
    for (int i = 0; i < 3; ++i) {
      const int to = zUp ? i : (i + 2) % 3; // (x, y, z) to (z, x, y)
      m[to] = right[i] * std::cos(c) + up[i] * std::sin(c);
      m[4 + to] = up[i] * std::cos(c) - right[i] * std::sin(c);
    }
    return m;
  }
  void look(scene::UpAxisDetector &detector, float yaw, float pitch, bool zUp, int frames = 600, float roll = 0) {
    for (int i = 0; i < frames; ++i)
      detector.observe(camera(yaw, pitch, zUp, roll));
  }
} // namespace

int main() try {
  for (const bool zUp : {true, false}) {
    const uint32_t axis = zUp ? 2 : 1;
    scene::UpAxisDetector fresh;
    look(fresh, zUp ? 90.f : 0.f, 0, zUp);
    require(fresh.resolve(3) == axis, "A level camera along an axis does not find the up axis");
    scene::UpAxisDetector detector;
    for (int yaw = 0; yaw < 360; yaw += 5)
      look(detector, float(yaw), 0, zUp, 10);
    require(detector.resolve(3) == axis, "A camera turning about does not find the up axis");
    for (int yaw = 0; yaw < 360; yaw += 5)
      for (int pitch = -89; pitch <= 89; pitch += 2) {
        look(detector, float(yaw), float(pitch), zUp, 200);
        require(detector.resolve(3) == axis, "Looking steeply down or up turns the world over");
      }
    look(detector, 90, 60, zUp, 600, 5);
    look(detector, 0, 60, zUp, 600, 5);
    require(detector.resolve(3) == axis, "A slight roll turns the world over");
    // Another game's world, or this one's after a menu's.
    for (int turn = 0; turn < 10; ++turn)
      for (int yaw = 0; yaw < 360; yaw += 5)
        look(detector, float(yaw), 20, !zUp, 4);
    require(detector.resolve(3) == (zUp ? 1u : 2u), "The up axis never changes");
    require(detector.resolve(0) == 0, "A set axis is not kept");
  }
  std::puts("Up axis passed");
  return 0;
} catch (const std::exception &error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
