// A splash's particles at launch (physics/physx_world.h launchSplash): each kind throws
// water up from the surface, none of it closer than the spacing (PBD would blow it apart),
// within its budget, the same for the same seed.
#include "physics/physx_world.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
} // namespace

int main() {
  using namespace remix;
  const float up[3] = {0, 0, 1}, spacing = .05f, metersPerUnit = .0254f;
  for (uint32_t kind : {REMIXAPI_SPLASH_IMPACT_EXT, REMIXAPI_SPLASH_PLUME_EXT, REMIXAPI_SPLASH_WAKE_EXT}) {
    scene::Splash splash;
    splash.kind = kind;
    splash.position[0] = 100, splash.position[1] = -40, splash.position[2] = 20; // inches
    splash.velocity[0] = kind == REMIXAPI_SPLASH_WAKE_EXT ? 120.f : 0.f;
    splash.radius = 6;
    splash.energy = kind == REMIXAPI_SPLASH_PLUME_EXT ? 4.f : 1.f;
    splash.seed = 7;
    const auto launch = physics::launchSplash(splash, metersPerUnit, up, spacing, 1, 1, 8192);
    const size_t n = launch.positions.size() / 3;
    require(n > 50 && launch.velocities.size() == launch.positions.size(), "A splash threw no water");
    const float surface = splash.position[2] * metersPerUnit;
    float rising = 0;
    for (size_t i = 0; i < n; ++i) {
      require(launch.positions[i * 3 + 2] >= surface, "Water started below the surface");
      rising += launch.velocities[i * 3 + 2];
      for (size_t j = i + 1; j < n; ++j) {
        float d = 0;
        for (int k = 0; k < 3; ++k) {
          const float e = launch.positions[i * 3 + k] - launch.positions[j * 3 + k];
          d += e * e;
        }
        require(std::sqrt(d) >= spacing * .99f, "Two particles started closer than the spacing");
      }
    }
    require(rising / float(n) > .5f, "A splash's water did not rise");
    const auto again = physics::launchSplash(splash, metersPerUnit, up, spacing, 1, 1, 8192);
    require(again.positions == launch.positions && again.velocities == launch.velocities,
            "The same seed threw different water");
    const auto small = physics::launchSplash(splash, metersPerUnit, up, spacing, 1, 1, 40);
    require(small.positions.size() / 3 == std::min<size_t>(40, n), "A splash went past its budget");
  }
  std::puts("splash launch ok");
}
