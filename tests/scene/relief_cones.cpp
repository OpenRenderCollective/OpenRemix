// SCCR cone maps (scene/relief_cones.h) against brute-force references on
// synthetic height fields, ported from Remix Plus's
// tests/rtx/unit/test_pom_cone_map.cpp (MIT; src/native/scene/LICENSE-sccr.txt).
// Soundness: the stored (quantised) cone never exceeds the brute-force relaxed
// cone at any texel; without a ray walk never the conservative one; coarse
// cones are conservative, alone and mixed with generated tiles. Tightness is
// reported, not asserted.
#include "scene/relief_cones.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>

namespace relief = remix::scene::relief;

namespace {
  constexpr float pi = 3.14159265358979f;
  void require(bool value, const char *what) {
    if (!value) {
      std::fprintf(stderr, "Relief cone test failed: %s\n", what);
      std::exit(1);
    }
  }
  relief::DepthField makeField(int width, int height, const std::function<float(int, int)> &heightAt) {
    relief::DepthField field;
    field.width = uint32_t(width);
    field.height = uint32_t(height);
    field.depth.resize(size_t(width) * height);
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x)
        field.depth[size_t(y) * width + x] = 1 - std::round(std::clamp(heightAt(x, y), 0.f, 1.f) * 255) / 255;
    return field;
  }
  uint32_t farLevelsFor(uint32_t width, uint32_t height) {
    uint32_t levels = 0;
    if (width == height && width > 1 && (width & (width - 1)) == 0)
      while ((1u << (levels + 1)) <= width)
        ++levels;
    return levels;
  }
  // The relaxed cone by definition: every candidate within one texture width,
  // each ray walked until it leaves the field or passes the bottom.
  float bruteForceRatio(const relief::DepthField &field, int px, int py) {
    const int w = int(field.width), h = int(field.height);
    const float texelU = 1.f / float(w), texelV = 1.f / float(h);
    const float depthP = field.at(px, py);
    float ratio = 1;
    if (depthP <= 0)
      return ratio;
    const int maxWalk = 2 * std::max(w, h);
    for (int dy = -(h - 1); dy <= h - 1; ++dy)
      for (int dx = -(w - 1); dx <= w - 1; ++dx) {
        if (dx == 0 && dy == 0)
          continue;
        const float depthQ = field.at(px + dx, py + dy);
        const float span = float(std::max(std::abs(dx), std::abs(dy)));
        float t = 1;
        for (int i = 1; i <= maxWalk; ++i) {
          const float tNext = 1 + float(i) / span, depthNext = tNext * depthQ;
          if (depthNext > 1)
            break;
          const int sx = px + int(std::floor(float(dx) * tNext + .5f));
          const int sy = py + int(std::floor(float(dy) * tNext + .5f));
          if (field.at(sx, sy) > depthNext)
            break;
          t = tNext;
        }
        const float exitDepth = t * depthQ;
        if (exitDepth < depthP)
          ratio = std::min(ratio, std::hypot(float(dx) * t * texelU, float(dy) * t * texelV) / (depthP - exitDepth));
      }
    return ratio;
  }
  // The conservative cone by definition: no point of the field inside it.
  float bruteForceConservativeRatio(const relief::DepthField &field, int px, int py) {
    const int w = int(field.width), h = int(field.height);
    const float texelU = 1.f / float(w), texelV = 1.f / float(h);
    const float depthP = field.at(px, py);
    float ratio = 1;
    for (int dy = -(h - 1); dy <= h - 1; ++dy)
      for (int dx = -(w - 1); dx <= w - 1; ++dx) {
        const float depthQ = field.at(px + dx, py + dy);
        if ((dx == 0 && dy == 0) || depthQ >= depthP)
          continue;
        ratio = std::min(ratio, std::hypot(float(dx) * texelU, float(dy) * texelV) / (depthP - depthQ));
      }
    return ratio;
  }
  // The cone the shader reads back (G squared).
  float readBack(float ratio) {
    const float g = relief::storedCone(ratio);
    return g * g;
  }
  bool above(float value, float reference) { return value > reference * (1 + 1e-5f) + 1e-7f; }

  void checkField(const std::string &name, const relief::DepthField &field, uint32_t radius, uint32_t raySteps) {
    const relief::GenerationParams params{radius, raySteps, farLevelsFor(field.width, field.height)};
    const auto pyramid = relief::maxPyramid(field, params.farLevels);
    double tightness = 0;
    int count = 0;
    for (int y = 0; y < int(field.height); ++y)
      for (int x = 0; x < int(field.width); ++x) {
        const float generated = relief::coneRatio(pyramid, params, x, y);
        const float reference = bruteForceRatio(field, x, y);
        if (above(readBack(generated), reference)) {
          std::fprintf(stderr, "%s: texel (%d, %d) generated %g > brute force %g\n", name.c_str(), x, y, generated,
                       reference);
          require(false, "the cone generator is sound");
        }
        require(readBack(generated) <= generated, "the quantised cone never exceeds the computed one");
        if (reference > 0) {
          tightness += readBack(generated) / reference;
          ++count;
        }
      }
    std::printf("  %-8s %2ux%-2u radius %2u, ray steps %u: sound, tightness %.3f\n", name.c_str(), field.width,
                field.height, radius, raySteps, count ? tightness / count : 1.0);
  }
  void checkConservative(const std::string &name, const relief::DepthField &field, uint32_t radius) {
    const relief::GenerationParams params{radius, 0, farLevelsFor(field.width, field.height)};
    const auto pyramid = relief::maxPyramid(field, params.farLevels);
    for (int y = 0; y < int(field.height); ++y)
      for (int x = 0; x < int(field.width); ++x)
        require(!above(readBack(relief::coneRatio(pyramid, params, x, y)), bruteForceConservativeRatio(field, x, y)),
                "cones without a ray walk are conservative");
    std::printf("  %-8s %2ux%-2u radius %2u, no ray walk: conservative\n", name.c_str(), field.width, field.height,
                radius);
  }
  void checkCoarse(const std::string &name, const relief::DepthField &field, uint32_t shift, bool relaxed) {
    const auto coarse = relief::coarseRatios(field, shift);
    require(coarse.size() == field.depth.size(), "coarse cones cover the field");
    const relief::GenerationParams conservativeParams{8, 0, farLevelsFor(field.width, field.height)},
        relaxedParams{8, 8, conservativeParams.farLevels};
    const auto pyramid = relief::maxPyramid(field, conservativeParams.farLevels);
    for (int y = 0; y < int(field.height); ++y)
      for (int x = 0; x < int(field.width); ++x) {
        const float ratio = coarse[size_t(y) * field.width + x], stored = readBack(ratio);
        require(stored <= ratio, "a quantised coarse cone never exceeds the computed one");
        const float conservative = bruteForceConservativeRatio(field, x, y);
        if (above(ratio, conservative)) {
          std::fprintf(stderr, "%s: texel (%d, %d) coarse %g > conservative %g\n", name.c_str(), x, y, ratio,
                       conservative);
          require(false, "coarse cones are conservative");
        }
        // A map part way through generation: about a third of its 8x8 tiles.
        const bool generated = ((x / 8) * 7 + (y / 8) * 3) % 3 == 0;
        require(
            !above(generated ? readBack(relief::coneRatio(pyramid, conservativeParams, x, y)) : stored, conservative),
            "a partly generated conservative map is conservative");
        if (relaxed) {
          const float reference = bruteForceRatio(field, x, y);
          require(!above(conservative, reference) && !above(ratio, reference),
                  "conservative and coarse cones are within the relaxed one");
          require(!above(generated ? readBack(relief::coneRatio(pyramid, relaxedParams, x, y)) : stored, reference),
                  "a partly generated relaxed map is sound");
        }
      }
    std::printf("  %-8s %2ux%-2u coarse cells of %u: sound\n", name.c_str(), field.width, field.height, 1u << shift);
  }
} // namespace

int main() {
  std::mt19937 rng(1234);
  std::uniform_real_distribution<float> uniform(0, 1);
  std::vector<float> noise(64 * 64), spikes(64 * 64);
  for (auto &v : noise)
    v = uniform(rng);
  for (auto &v : spikes)
    v = uniform(rng) < .03f ? uniform(rng) : 0.f;
  struct Shape {
    std::string name;
    std::function<float(int, int, int, int)> heightAt;
  };
  const std::vector<Shape> shapes = {
      {"plateau", [](int x, int y, int w,
                     int h) { return x >= w / 4 && x < 3 * w / 4 && y >= h / 4 && y < 3 * h / 4 ? 1.f : 0.f; }},
      {"steps", [](int x, int, int w, int) { return float((x * 4) / w) / 3; }},
      {"sine", [](int x, int y, int w,
                  int h) { return .5f + .5f * std::sin(2 * pi * 2 * x / w) * std::sin(2 * pi * 3 * y / h); }},
      {"spikes", [&](int x, int y, int, int) { return spikes[size_t(y) * 64 + x]; }},
      {"noise", [&](int x, int y, int, int) { return noise[size_t(y) * 64 + x]; }},
  };
  auto field = [&](const Shape &shape, int w, int h) {
    return makeField(w, h, [&](int x, int y) { return shape.heightAt(x, y, w, h); });
  };
  struct Config {
    int width, height;
    uint32_t radius, raySteps;
  };
  // Square powers of two (the pyramid search) with and without a near field
  // and walk; other maps (the window bound).
  const Config configs[] = {{32, 32, 8, 8}, {32, 32, 2, 4}, {32, 32, 2, 8},
                            {32, 32, 8, 0}, {24, 24, 4, 8}, {32, 16, 4, 8}};
  for (const auto &c : configs)
    for (const auto &shape : shapes)
      checkField(shape.name, field(shape, c.width, c.height), c.radius, c.raySteps);
  const Config conservative[] = {{32, 32, 8, 0}, {32, 32, 2, 0}, {24, 24, 4, 0}, {32, 16, 4, 0}};
  for (const auto &c : conservative)
    for (const auto &shape : shapes)
      checkConservative(shape.name, field(shape, c.width, c.height), c.radius);
  struct Coarse {
    int width;
    uint32_t shift;
    bool relaxed;
  };
  const Coarse coarse[] = {{32, 3, true}, {32, 2, true}, {64, 3, false}, {64, 4, false}};
  for (const auto &c : coarse)
    for (const auto &shape : shapes)
      checkCoarse(shape.name, field(shape, c.width, c.width), c.shift, c.relaxed);
  // The generator's parameters as Remix Plus chooses them, and coarse cones
  // only for square power-of-two maps wider than a tile.
  require(relief::generationParams(256, 256, 2, 4) == relief::GenerationParams{2, 4, 8} &&
              relief::generationParams(256, 256, 2, 0) == relief::GenerationParams{0, 0, 8} &&
              relief::generationParams(300, 200, 2, 4) == relief::GenerationParams{8, 4, 0} &&
              relief::generationParams(64, 64, 99, 99) == relief::GenerationParams{32, 64, 6},
          "generation parameters follow Remix Plus");
  require(relief::coarseCones(128, 128) && !relief::coarseCones(64, 64) && !relief::coarseCones(128, 64) &&
              !relief::coarseCones(96, 96) && relief::coarseRatios(field(shapes[0], 64, 64)).empty(),
          "coarse cones for square power-of-two maps past one tile");
  // The visit cap only narrows the cone.
  {
    const auto f = field(shapes[2], 64, 64);
    const relief::GenerationParams params{2, 4, 6};
    const auto pyramid = relief::maxPyramid(f, 6);
    for (int y = 0; y < 64; y += 5)
      for (int x = 0; x < 64; x += 3)
        require(relief::coneRatio(pyramid, params, x, y, nullptr, 16) <= relief::coneRatio(pyramid, params, x, y),
                "a lowered visit cap narrows cones only");
  }
  std::puts("Relief cone maps: sound against brute force, conservative and coarse variants passed");
  return 0;
}
