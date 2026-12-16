// The lens flares' optics (postfx/lens.h), without a GPU.
#include "postfx/lens.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
using namespace remix::postfx::optics;
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
bool near(double a, double b, double tolerance) { return std::abs(a - b) <= tolerance; }
int main() {
  // Fresnel: straight on, at Brewster's angle and past total reflection.
  require(near(reflectance(1, 1.5, 1, 550, 0), .04, 1e-9), "Bare glass reflects 4% straight on");
  require(near(reflectance(1.5, 1, std::cos(.8), 550, 0), 1, 1e-12),
          "Light is totally reflected past the critical angle");
  const double brewster = std::atan(1.5);
  const double rs = std::pow(std::sin(brewster - std::asin(std::sin(brewster) / 1.5)), 2);
  require(near(reflectance(1, 1.5, std::cos(brewster), 550, 0), rs / 2, 1e-9),
          "Only one polarization reflects at Brewster's angle");
  // A quarter-wave coating is darkest at its own wavelength.
  double darkest = 0, least = 1;
  for (int nm = 400; nm <= 700; nm += 5)
    if (const double r = reflectance(1, 1.7, 1, nm, 550); r < least)
      least = r, darkest = nm;
  require(near(darkest, 550, 5) && least < .004 && reflectance(1, 1.7, 1, 420, 550) > 3 * least,
          "A quarter-wave coating reflects least at its design wavelength");
  require(near(reflectance(1, 1.9044, 1, 550, 550), 0, 1e-9),
          "An ideal coating reflects nothing at its design wavelength");
  // Dispersion: the Abbe number comes back out of the indices.
  const double nF = refractiveIndex(1.5168, 64.17, 486.13), nC = refractiveIndex(1.5168, 64.17, 656.27);
  require(near(.5168 / (nF - nC), 64.17, .01) && near(refractiveIndex(1.5168, 64.17, 587.56), 1.5168, 1e-9),
          "Dispersion does not follow the Abbe number");

  for (uint32_t index = 0; index < builtinCount; ++index) {
    const auto &lens = builtin(index);
    const auto focus = paraxial(lens);
    std::printf("%s: focal length %.3f mm, back focus %.3f mm, f/%.2f\n", lens.name.c_str(), focus.focal,
                focus.backFocus, focus.openStop);
    require(near(focus.focal, lens.focal, .02 * lens.focal), "A built-in lens misses its published focal length");
    Settings settings;
    std::string error;
    const auto start = std::chrono::steady_clock::now();
    const auto model = build(lens, settings, error);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    require(error.empty() && model.pairs == pairCount(uint32_t(lens.surfaces.size() - 1)),
            "A lens's ghosts are not every pair of its surfaces");
    require(!model.ghosts.empty() && model.ghosts.size() <= settings.ghosts, "A lens kept no ghosts, or too many");
    double kept = 0;
    for (size_t i = 0; i < model.ghosts.size(); ++i) {
      require(!i || model.ghosts[i].energy <= model.ghosts[i - 1].energy, "Ghosts are not brightest first");
      kept += model.ghosts[i].energy;
    }
    for (size_t c = 0; c < 3; ++c) {
      double sum = 0;
      for (uint32_t k = 0; k < model.wavelengths; ++k)
        sum += model.colour[k][c];
      require(near(sum, 1, 1e-5), "The wavelengths do not add up to white");
    }
    // A ray and its mirror image across the meridional plane stay mirror images.
    bool any = false;
    for (const auto &ghost : model.ghosts) {
      const auto &b = ghost.bounds[0];
      if (b.x1 <= b.x0)
        continue;
      any = true;
      require(near(b.x0, -b.x1, 1e-3), "A ghost of light along the axis is not centred");
      const auto up = trace(model, ghost.first, ghost.second, 1, .3 * b.x1, .4 * b.y, .1);
      const auto down = trace(model, ghost.first, ghost.second, 1, .3 * b.x1, -.4 * b.y, .1);
      require(up.valid == down.valid && (!up.valid || (near(up.x, down.x, 1e-9) && near(up.y, -down.y, 1e-9))),
              "Tracing is not symmetric");
    }
    require(any, "No ghost reaches the sensor from the axis");
    // Coatings dim the ghosts.
    settings.coating = 0;
    const auto bare = build(lens, settings, error);
    double uncoated = 0;
    for (const auto &ghost : bare.ghosts)
      uncoated += ghost.energy;
    require(uncoated > 4 * kept, "Coatings do not dim the ghosts");
    settings.coating = .5f;
    double half = 0;
    for (const auto &ghost : build(lens, settings, error).ghosts)
      half += ghost.energy;
    require(half > 2 * kept && half < .5 * uncoated, "A coating's strength has no say");
    std::printf("  %zu of %u ghosts, %.1f ms; uncoated %.0f times the light; strongest:", model.ghosts.size(),
                model.pairs, ms, uncoated / kept);
    for (size_t i = 0; i < 4 && i < model.ghosts.size(); ++i)
      std::printf(" %u-%u", model.ghosts[i].first, model.ghosts[i].second);
    std::puts("");
  }

  // A prescription's text, and what it refuses.
  Prescription lens;
  std::string error;
  const char *singlet = "# a biconvex singlet\nname Singlet \n 50 5 1.5168 64.17 20 # front\n-50 2 1 0 20\nstop 0 10\n";
  require(parse(singlet, lens, error) && lens.name == "Singlet" && lens.surfaces.size() == 3 && lens.surfaces[2].stop,
          "A valid prescription was refused");
  // The lensmaker's equation, thick lens.
  const double n = 1.5168, power = (n - 1) * (2. / 50 - (n - 1) * 5 / (n * 50 * 50));
  require(near(paraxial(lens).focal, 1 / power, .01), "The focal length does not follow the lensmaker's equation");
  for (const char *bad :
       {"", "50 5 1.5 64 20\n-50 2 1 0 20\n", "50 5 1.5 64\nstop 1 5\n", "50 5 1.5 64 x\nstop 1 5\n",
        "50 5 1.5 64 200\n-50 2 1 0 20\nstop 0 10\n", "50 -5 1.5 64 20\n-50 2 1 0 20\nstop 0 10\n",
        "50 5 nan 64 20\n-50 2 1 0 20\nstop 0 10\n", "50 5 1.5 64 20\nstop 1 5\n-50 2 1 0 20\n",
        "50 5 1.5 64 20 7\n-50 2 1 0 20\nstop 0 10\n", "50 5 1.5 64 20\n-50 2 1.5 64 20\nstop 0 10\n"}) {
    error.clear();
    require(!parse(bad, lens, error) && !error.empty(), "A malformed prescription was accepted, or without a reason");
  }
  require(lens.name == "Singlet", "A refused prescription replaced the lens");
  error.clear();
  require(parse("-50 5 1.5 64 20\n50 2 1 0 20\nstop 1 10\n", lens, error) && build(lens, {}, error).surfaces.empty() &&
              !error.empty(),
          "A diverging lens formed an image");
  std::puts("Lens optics tests passed");
}
