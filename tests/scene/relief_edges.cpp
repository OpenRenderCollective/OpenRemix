// The height map edits of SCCR displacement (scene/relief_edges.h) against
// their definition by brute force, and what they do to a cliff and to a
// grooved side.
#include "scene/relief_edges.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace relief = remix::scene::relief;

namespace {
  void require(bool value, const std::string &what) {
    if (!value) {
      std::fprintf(stderr, "Relief edge test failed: %s\n", what.c_str());
      std::exit(1);
    }
  }
  void serial(size_t count, const std::function<void(size_t)> &body) {
    for (size_t i = count; i-- > 0;)
      body(i);
  }
  using Map = std::vector<float>;
  Map make(uint32_t width, uint32_t height, const std::function<float(uint32_t, uint32_t)> &at) {
    Map map(size_t(width) * height);
    for (uint32_t y = 0; y < height; ++y)
      for (uint32_t x = 0; x < width; ++x)
        map[size_t(y) * width + x] = std::clamp(at(x, y), 0.f, 1.f);
    return map;
  }
  float noise(uint32_t x, uint32_t y) {
    uint32_t h = x * 374761393u + y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 65535;
  }
  float largest(const Map &a, const Map &b) {
    float most = 0;
    for (size_t i = 0; i < a.size(); ++i)
      most = std::max(most, std::fabs(a[i] - b[i]));
    return most;
  }

  // Every pair of texels: the ground is no lower than any other texel less its
  // drop along x and along y, and with a cut no higher than one plus its drop.
  void againstBruteForce() {
    const uint32_t w = 40, h = 24;
    const Map source = make(w, h, [](uint32_t x, uint32_t y) {
      return (x / 9 + y / 7) % 2 ? .75f + .2f * noise(x, y) : .3f * noise(x, y);
    });
    for (const float curve : {.6f, 1.f, 2.f})
      for (const float cut : {0.f, .5f, 1.f}) {
        relief::Edges edges;
        edges.soften = true;
        edges.maxAngle = 40;
        edges.curve = curve;
        edges.cut = cut;
        edges.minHeight = .1f;
        const auto params = relief::edgeParams(edges, .2f, w, h);
        Map edited = source;
        relief::editEdges(edited, w, h, params, serial);
        const auto drop = [&](int d) { return relief::edgeDrop(params, uint32_t(std::abs(d))); };
        const int radius = int(params.radius);
        const Map reference = make(w, h, [&](uint32_t x, uint32_t y) {
          const float here = source[y * w + x];
          float fill = here, low = here;
          for (int dy = -radius; dy <= radius; ++dy)
            for (int dx = -radius; dx <= radius; ++dx) {
              const uint32_t sx = uint32_t(((int(x) + dx) % int(w) + int(w)) % int(w)),
                             sy = uint32_t(((int(y) + dy) % int(h) + int(h)) % int(h));
              fill = std::max(fill, source[sy * w + sx] - drop(dx) - drop(dy));
              low = std::min(low, source[sy * w + sx] + drop(dx) + drop(dy));
            }
          return here + (std::max(here, fill - .1f) - here) * (1 - cut) + (std::min(here, low + .1f) - here) * cut;
        });
        require(largest(edited, reference) < 1e-5f, "the two passes give the envelope of every texel pair");
        for (size_t i = 0; i < source.size(); ++i)
          require((cut < 1 || edited[i] <= source[i] + 1e-6f) && (cut > 0 || edited[i] >= source[i] - 1e-6f),
                  "a fill only raises, a cut only lowers");
      }
  }

  // A cliff of a height becomes a slope of the angle asked for, as drawn.
  void cliff() {
    const uint32_t size = 512;
    const Map source = make(size, 4, [](uint32_t x, uint32_t) { return x >= 128 && x < 384 ? .9f : .2f; });
    for (const float depth : {.05f, .2f})
      for (const float angle : {20.f, 45.f, 70.f}) {
        relief::Edges edges;
        edges.soften = true;
        edges.maxAngle = angle;
        edges.curve = 1;
        const auto params = relief::edgeParams(edges, depth, size, 4);
        Map edited = source;
        relief::editEdges(edited, size, 4, params, serial);
        float steepest = 0;
        for (uint32_t x = 1; x < size; ++x)
          steepest = std::max(steepest, std::fabs(edited[x] - edited[x - 1]) * depth * float(size));
        // The reach is 128 texels at most: a shallow slope of a deep cliff ends in a step.
        if (.7f / params.step < 128)
          require(std::fabs(std::atan(steepest) * 57.29578f - angle) < .5f,
                  "a cliff becomes a slope of " + std::to_string(angle) + " degrees");
        require(edited[200] == source[200] && edited[384] > source[384], "its top stays, its foot is filled");
        edges.minHeight = .8f;
        edited = source;
        relief::editEdges(edited, size, 4, relief::edgeParams(edges, depth, size, 4), serial);
        require(edited == source, "an edge lower than the least height is kept");
      }
    const auto deep = relief::edgeParams({.soften = true}, .1f, 1024, 1024),
               shallow = relief::edgeParams({.soften = true}, .05f, 1024, 1024);
    require(std::fabs(shallow.step - 2 * deep.step) < 1e-6f, "half the depth allows twice the change per texel");
    require(!relief::edgeParams({.soften = true, .smooth = true}, 0, 64, 64).any() &&
                !relief::edgeParams({}, .1f, 64, 64).any(),
            "nothing without a depth or an edit");
  }

  // A slanted side with grooves down it: the grooves go, the side stays; level
  // ground keeps its texture.
  void grooves() {
    const uint32_t size = 128;
    const auto side = [](uint32_t x) { return std::clamp((float(x) - 40) / 16, 0.f, 1.f) * (x < 90) * .8f + .1f; };
    const Map plain = make(size, size, [&](uint32_t x, uint32_t) { return side(x); });
    const Map source = make(size, size, [&](uint32_t x, uint32_t y) {
      return side(x) + (x > 42 && x < 54 ? .02f * std::sin(float(y) * 6.2831853f / 8)
                        : x < 30         ? .002f * float(y % 2)
                                         : 0);
    });
    relief::Edges edges;
    edges.smooth = true;
    Map edited = source;
    relief::editEdges(edited, size, size, relief::edgeParams(edges, .1f, size, size), serial);
    float before = 0, after = 0, shift = 0;
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 44; x < 52; ++x) {
        const size_t i = size_t(y) * size + x;
        before += std::fabs(source[i] - plain[i]);
        after += std::fabs(edited[i] - plain[i]);
        shift += edited[i] - plain[i];
      }
    std::printf("  grooves on a side: %.0f%% left, the side %.5f off its place\n", 100 * after / before,
                shift / float(size * 8));
    require(after < .35f * before, "grooves down a side are evened out");
    require(std::fabs(shift / float(size * 8)) < .002f, "the side keeps its place");
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 2; x < 28; ++x)
        require(edited[size_t(y) * size + x] == source[size_t(y) * size + x], "level ground is untouched");
  }
} // namespace

int main() {
  againstBruteForce();
  cliff();
  grooves();
  const Map odd{0, 1, .5f, 0, 1, .5f};
  const Map half = relief::halveHeights(odd, 3, 2);
  require(half.size() == 1 && half[0] == .5f, "a level is the mean of the one above");
  std::puts("SCCR height map edits passed");
  return 0;
}
