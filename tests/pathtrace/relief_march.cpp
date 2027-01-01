// SCCR displacement, layer 1: a CPU copy of relief.glsl's march, self-shadow
// march, step LOD, depth offset and G-buffer record, kept in step with the
// GLSL, checked against linear reference marches over fields whose cones
// come from the production kernel (scene/relief_cones.h).
#include "scene/relief_cones.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace relief = remix::scene::relief;

namespace {
  void require(bool condition, const std::string &what) {
    if (!condition) {
      std::fprintf(stderr, "SCCR march test failed: %s\n", what.c_str());
      std::exit(1);
    }
  }
  struct V2 {
    float x = 0, y = 0;
  };
  struct V3 {
    float x = 0, y = 0, z = 0;
  };
  V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
  V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
  V3 mix(V3 a, V3 b, float w) { return a + (b - a) * w; }
  float clamp01(float v) { return std::min(std::max(v, 0.f), 1.f); }

  // A tiling height field sampled bilinearly (the GPU's linear filter) with
  // its stored cones (G at mip 0: the square root, rounded down to 1/255).
  struct Field {
    uint32_t size = 0;
    std::vector<float> height, cone;
    bool cones = true;
    float texel(const std::vector<float> &v, int x, int y) const {
      const int n = int(size);
      return v[size_t(((y % n) + n) % n) * size + size_t(((x % n) + n) % n)];
    }
    float bilinear(const std::vector<float> &v, V2 uv) const {
      const float fx = uv.x * float(size) - .5f, fy = uv.y * float(size) - .5f;
      const int x = int(std::floor(fx)), y = int(std::floor(fy));
      const float wx = fx - float(x), wy = fy - float(y);
      return (texel(v, x, y) * (1 - wx) + texel(v, x + 1, y) * wx) * (1 - wy) +
             (texel(v, x, y + 1) * (1 - wx) + texel(v, x + 1, y + 1) * wx) * wy;
    }
    // relief.glsl reliefSample, flat (no curve): (depth, cone ratio).
    V2 sample(V2 uv) const {
      const float g = bilinear(cone, uv);
      return {1 - bilinear(height, uv), cones ? g * g : 0.f};
    }
  };
  Field makeField(uint32_t size, int kind) {
    Field f;
    f.size = size;
    f.height.resize(size_t(size) * size);
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 0; x < size; ++x) {
        const float u = (x + .5f) / size, v = (y + .5f) / size;
        float h = 0;
        if (kind == 0) // flat at 0.6
          h = .6f;
        else if (kind == 1) // rolling bumps
          h = .5f + .3f * std::sin(u * 6.2831853f * 3) * std::cos(v * 6.2831853f * 2);
        else // bricks: plateaus with mortar grooves
          h = (std::fmod(u * 4, 1.f) < .1f || std::fmod(v * 8, 1.f) < .15f) ? .1f : .9f;
        f.height[size_t(y) * size + x] = std::round(clamp01(h) * 255) / 255;
      }
    relief::DepthField depths{size, size, {}};
    for (float h : f.height)
      depths.depth.push_back(1 - h);
    const auto params = relief::generationParams(size, size, 2, 4);
    const auto pyramid = relief::maxPyramid(depths, params.farLevels);
    f.cone.resize(f.height.size());
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 0; x < size; ++x)
        f.cone[size_t(y) * size + x] = relief::storedCone(relief::coneRatio(pyramid, params, int(x), int(y)));
    return f;
  }

  // relief.glsl reliefMarch.
  V3 march(const Field &f, V3 start, V2 dirUv, float minStep, uint32_t coneSteps, uint32_t maxSteps,
           uint32_t binarySteps, float refinePrecision, float maxDepth, bool &crossed, uint32_t &iterations) {
    const float rayRatio = std::hypot(dirUv.x, dirUv.y);
    V3 position = start, previous = start;
    float gap = 0, previousGap = 0;
    bool hasPrevious = false;
    crossed = false;
    for (uint32_t i = 0; i < maxSteps; ++i) {
      const V2 dc = f.sample({position.x, position.y});
      gap = dc.x - position.z;
      if (gap <= 0) {
        crossed = true;
        break;
      }
      if (position.z >= maxDepth)
        break;
      float advance = minStep;
      if (i < coneSteps && dc.y > 0)
        advance = std::max(dc.y * gap / (rayRatio + dc.y), minStep);
      advance = std::min(advance, maxDepth - position.z);
      previous = position;
      previousGap = gap;
      hasPrevious = true;
      position = position + V3{dirUv.x, dirUv.y, 1} * advance;
      ++iterations;
    }
    if (!crossed || !hasPrevious)
      return position;
    V3 above = previous, below = position;
    float aboveGap = previousGap, belowGap = gap;
    uint32_t bisections = binarySteps > 0 ? binarySteps - 1 : 0;
    bool falsePosition = binarySteps > 0;
    if (refinePrecision > 0) {
      const float bracket = below.z - above.z;
      const uint32_t needed = bracket > refinePrecision ? uint32_t(std::ceil(std::log2(bracket / refinePrecision))) : 0;
      if (needed <= bisections) {
        bisections = needed;
        falsePosition = false;
      }
    }
    for (uint32_t j = 0; j < bisections; ++j) {
      const V3 middle = (above + below) * .5f;
      const float middleGap = f.sample({middle.x, middle.y}).x - middle.z;
      if (middleGap > 0) {
        above = middle;
        aboveGap = middleGap;
      } else {
        below = middle;
        belowGap = middleGap;
      }
    }
    iterations += bisections;
    if (falsePosition) {
      const V3 secant = mix(above, below, clamp01(aboveGap / std::max(aboveGap - belowGap, 1e-6f)));
      const float secantGap = f.sample({secant.x, secant.y}).x - secant.z;
      if (secantGap > 0) {
        above = secant;
        aboveGap = secantGap;
      } else {
        below = secant;
        belowGap = secantGap;
      }
      ++iterations;
    }
    return mix(above, below, clamp01(aboveGap / std::max(aboveGap - belowGap, 1e-6f)));
  }

  // relief.glsl reliefSoftTerm and reliefPenumbra.
  float softTerm(float gap, float remaining, float minStep, float penumbra, float least) {
    const float width = remaining * penumbra + least;
    return remaining > 2 * minStep && width > 0 ? clamp01(gap / width) : 1.f;
  }
  float penumbraOf(float softness, float cot) {
    cot = std::max(cot, .57735f);
    return softness * (1 + cot * cot) / cot;
  }

  // relief.glsl reliefMarchVisibility.
  float marchVisibility(const Field &f, V3 start, V2 dirUv, float minStep, uint32_t coneSteps, uint32_t maxSteps,
                        uint32_t binarySteps, float refinePrecision, float texelDepth, float penumbra = 0,
                        float least = 0) {
    const float occludedDepth = texelDepth - 1.5f * minStep, litDepth = texelDepth - .5f * minStep;
    float soft = 1;
    const float rayRatio = std::hypot(dirUv.x, dirUv.y);
    V3 position = start, above = start;
    float gap = 1, aboveGap = 0;
    bool hasPrevious = false;
    for (uint32_t i = 0; i < maxSteps; ++i) {
      if (position.z >= texelDepth)
        return soft;
      const V2 dc = f.sample({position.x, position.y});
      gap = dc.x - position.z;
      if (gap <= 0)
        break;
      float advance = minStep;
      if (i < coneSteps && dc.y > 0)
        advance = std::max(dc.y * gap / (rayRatio + dc.y), minStep);
      const float remaining = texelDepth - position.z;
      soft = std::min(soft, softTerm(gap, remaining, minStep, penumbra, least));
      above = position;
      aboveGap = gap;
      hasPrevious = true;
      position = position + V3{dirUv.x, dirUv.y, 1} * std::min(advance, remaining);
      if (advance >= remaining)
        position.z = texelDepth;
    }
    if (gap > 0)
      return soft;
    if (!hasPrevious)
      return clamp01(1.5f - (texelDepth - position.z) / minStep);
    V3 below = position;
    float belowGap = gap;
    if (below.z <= occludedDepth)
      return 0;
    if (above.z >= litDepth)
      return soft;
    uint32_t bisections = binarySteps > 0 ? binarySteps - 1 : 0;
    bool falsePosition = binarySteps > 0;
    if (refinePrecision > 0) {
      const float bracket = below.z - above.z;
      const uint32_t needed = bracket > refinePrecision ? uint32_t(std::ceil(std::log2(bracket / refinePrecision))) : 0;
      if (needed <= bisections) {
        bisections = needed;
        falsePosition = false;
      }
    }
    for (uint32_t j = 0; j < bisections; ++j) {
      const V3 middle = (above + below) * .5f;
      const float middleGap = f.sample({middle.x, middle.y}).x - middle.z;
      if (middleGap > 0) {
        above = middle;
        aboveGap = middleGap;
        soft = std::min(soft, softTerm(middleGap, texelDepth - middle.z, minStep, penumbra, least));
        if (above.z >= litDepth)
          return soft;
      } else {
        below = middle;
        belowGap = middleGap;
        if (below.z <= occludedDepth)
          return 0;
      }
    }
    if (falsePosition) {
      const V3 secant = mix(above, below, clamp01(aboveGap / std::max(aboveGap - belowGap, 1e-6f)));
      const float secantGap = f.sample({secant.x, secant.y}).x - secant.z;
      if (secantGap > 0) {
        above = secant;
        aboveGap = secantGap;
      } else {
        below = secant;
        belowGap = secantGap;
      }
    }
    const V3 hit = mix(above, below, clamp01(aboveGap / std::max(aboveGap - belowGap, 1e-6f)));
    return std::min(clamp01(1.5f - (texelDepth - hit.z) / minStep), soft);
  }

  // relief.glsl reliefFade: pixels the relief spans, then the fade.
  float fade(float worldDepth, float cosView, float pixelWorld, float start, float end) {
    if (!(start > end) || !(pixelWorld > 0))
      return 1;
    const float slope = std::sqrt(1 - cosView * cosView) / std::max(cosView, .1f);
    return clamp01((worldDepth * std::min(std::max(slope, 1.f), 10.f) / pixelWorld - end) / (start - end));
  }

  // relief.glsl reliefWallNormal in the texture's frame: n the plain normal,
  // map the normal map's value on a plane at (along, up), both in UV.
  template <class Map>
  V3 wallNormal(V2 gradient, float worldDepth, V2 units, V2 at, float depth, V3 n, const Map &map) {
    const auto normalized = [](V3 v) { return v * (1 / std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)); };
    const V3 wall = normalized({gradient.x * worldDepth / units.x, gradient.y * worldDepth / units.y, 1});
    V3 w{std::fabs(wall.x), std::fabs(wall.y), wall.z};
    w = w * (1 / (w.x + w.y + w.z));
    w = {w.x < .02f ? 0 : w.x, w.y < .02f ? 0 : w.y, w.z < .02f ? 0 : w.z};
    w = w * (1 / (w.x + w.y + w.z));
    if (!(w.z < .999f))
      return n;
    V3 blended = n * w.z;
    if (w.x > 0) {
      const V3 t = map(V2{at.y, -worldDepth * depth / units.y});
      blended = blended + V3{t.z * wall.x, t.x + wall.y, t.y + wall.z} * w.x;
    }
    if (w.y > 0) {
      const V3 t = map(V2{at.x, -worldDepth * depth / units.x});
      blended = blended + V3{t.x + wall.x, t.z * wall.y, t.y + wall.z} * w.y;
    }
    return normalized({blended.x, blended.y, std::max(blended.z, .001f)});
  }

  // relief.glsl reliefFootprintLod.
  struct StepLod {
    bool skip = false;
    float minStep = 0, refinePrecision = 0;
  };
  StepLod footprintLod(float parallaxUv, float footprintUv, float maxDepth, float minStep, float scale) {
    StepLod lod;
    lod.minStep = minStep;
    if (scale <= 0 || footprintUv <= 0)
      return lod;
    const float footprints = parallaxUv * scale / footprintUv;
    if (footprints < .25f) {
      lod.skip = true;
      return lod;
    }
    const float footprintDepth = maxDepth / footprints;
    lod.minStep = std::min(std::max(minStep, footprintDepth), maxDepth);
    lod.refinePrecision = .5f * footprintDepth;
    return lod;
  }

  // relief.glsl reliefPack and its readers (half via the IEEE bits).
  uint32_t halfBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, 4);
    const uint32_t sign = bits >> 16 & 0x8000u;
    const float a = std::min(std::fabs(v), 65504.f);
    if (a < 6.1035156e-5f)
      return sign | uint32_t(std::lround(a / 5.9604645e-8f));
    std::memcpy(&bits, &a, 4);
    bits += 0x1000u;
    return sign | ((bits >> 23) - 112) << 10 | (bits >> 13 & 0x3ffu);
  }
  float halfValue(uint32_t h) {
    const uint32_t e = h >> 10 & 31, m = h & 1023;
    const float v = e ? std::ldexp(1.f + float(m) / 1024, int(e) - 15) : std::ldexp(float(m), -24);
    return h & 0x8000u ? -v : v;
  }
  struct Record {
    uint32_t x = 0, y = 0, z = 0, w = 0;
  };
  Record pack(V2 uv, uint32_t triangle, uint32_t surface, bool shell, bool flipped, float depthOffset) {
    const uint32_t id = surface + 1;
    if (triangle >= 0x1000000u || id >= 0x400000u)
      return {};
    Record r;
    std::memcpy(&r.x, &uv.x, 4);
    std::memcpy(&r.y, &uv.y, 4);
    r.z = triangle | (shell ? 1u << 24 : 0u) | (flipped ? 1u << 25 : 0u) | (id >> 16) << 26;
    r.w = (id & 0xffffu) | halfBits(depthOffset) << 16;
    return r;
  }
  uint32_t recordSurface(Record r) { return ((r.z >> 26) << 16 | (r.w & 0xffffu)) - 1; }

  // The first crossing of a 256-step linear march (the Cone Error debug
  // view's reference) against the cone march, over many rays.
  void marchAgainstReference(const char *name, const Field &field) {
    uint32_t state = 12345;
    auto random = [&] {
      state = state * 1664525u + 1013904223u;
      return float(state >> 8) / 16777216.f;
    };
    Field linear = field;
    linear.cones = false;
    // With the reference's shortest step and a full refinement the cone
    // march finds the reference's hit on smooth fields. Cones are made from
    // texels and read filtered, as in Remix Plus, so on hard edges (bricks) a
    // relaxed step can cross a corner thinner than a texel and come out the
    // other side: a few percent of the rays there, reported and bounded. The
    // default budget (64 iterations, 16 cone steps, 5 refinement steps) adds
    // its linear tail's misses of thin features.
    for (const bool budget : {false, true}) {
      size_t rays = 0, far = 0;
      double coneIterations = 0, linearIterations = 0;
      for (int i = 0; i < 4000; ++i) {
        const float angle = random() * 6.2831853f, slope = .05f + random() * .6f;
        const V2 dirUv{std::cos(angle) * slope, std::sin(angle) * slope};
        const V3 start{random(), random(), 0};
        bool crossed = false, referenceCrossed = false;
        uint32_t iterations = 0, referenceIterations = 0;
        const float samples = budget ? 64 * (1 - .75f / std::sqrt(1 + slope * slope)) : 256;
        const uint32_t coneSteps = budget ? 16 : 255;
        const V3 hit = march(field, start, dirUv, 1 / samples, coneSteps, coneSteps + uint32_t(std::ceil(samples)) + 1,
                             budget ? 5 : 16, 0, 1, crossed, iterations);
        const V3 reference =
            march(linear, start, dirUv, 1.f / 256, 0, 257, 5, 0, 1, referenceCrossed, referenceIterations);
        require(crossed || !referenceCrossed, std::string(name) + ": the march crosses the field");
        const float texels = std::hypot(hit.x - reference.x, hit.y - reference.y) * float(field.size);
        far += texels > 2;
        ++rays;
        coneIterations += iterations;
        linearIterations += referenceIterations;
      }
      std::printf("  %-6s %s: %.2f%% of %zu rays more than 2 texels off, %.1f steps vs %.1f linear\n", name,
                  budget ? "default budget" : "fine steps    ", 100.0 * double(far) / double(rays), rays,
                  coneIterations / double(rays), linearIterations / double(rays));
      require(double(far) / double(rays) < (budget ? .1 : .05),
              std::string(name) + ": cone march hits match the linear reference");
    }
  }
} // namespace

int main() {
  // A flat field: every ray crosses at its depth, wherever it starts.
  {
    const Field flat = makeField(64, 0);
    bool crossed;
    uint32_t iterations = 0;
    const V3 hit = march(flat, {.3f, .7f, 0}, {.2f, -.1f}, 1.f / 32, 16, 64, 5, 0, 1, crossed, iterations);
    require(crossed && std::fabs(hit.z - (1 - flat.height[0])) < 1e-3f, "a flat field is crossed at its depth");
    require(std::fabs(hit.x - (.3f + .2f * hit.z)) < 1e-4f && std::fabs(hit.y - (.7f - .1f * hit.z)) < 1e-4f,
            "the crossing lies on the ray");
  }
  marchAgainstReference("bumps", makeField(64, 1));
  marchAgainstReference("bricks", makeField(128, 2));

  // Step LOD.
  {
    const StepLod off = footprintLod(.1f, .01f, 1, 1.f / 64, 0);
    require(!off.skip && off.minStep == 1.f / 64 && off.refinePrecision == 0, "step LOD off changes nothing");
    require(footprintLod(.001f, .01f, 1, 1.f / 64, 1).skip, "a march under a quarter footprint takes one sample");
    const StepLod coarse = footprintLod(.1f, .01f, 1, 1.f / 64, 1);
    require(!coarse.skip && std::fabs(coarse.minStep - .1f) < 1e-6f && std::fabs(coarse.refinePrecision - .05f) < 1e-6f,
            "steps are no shorter than one footprint, refinement stops at half a footprint");
    require(footprintLod(.1f, .01f, 1, 1.f / 64, 2).minStep < coarse.minStep, "a larger scale takes finer steps");
  }

  // Self-shadows: a pit in a plateau. A texel in the pit is shadowed by the
  // wall toward the light, a texel on the plateau is lit.
  {
    Field pit = makeField(64, 0);
    for (uint32_t y = 0; y < 64; ++y)
      for (uint32_t x = 0; x < 64; ++x) {
        const bool inside = x >= 24 && x < 40 && y >= 24 && y < 40;
        pit.height[size_t(y) * 64 + x] = inside ? 0.f : 1.f;
      }
    pit.cones = false;
    const V2 dirUv{-.5f, 0}; // the light ray moves toward -u as it descends
    auto visibility = [&](V2 uv) {
      const float texelDepth = pit.sample(uv).x;
      if (texelDepth <= 0)
        return 1.f;
      const float minStep = 1.f / 64;
      return marchVisibility(pit, {uv.x - dirUv.x * texelDepth, uv.y - dirUv.y * texelDepth, 0}, dirUv, minStep, 8,
                             8 + uint32_t(std::ceil(texelDepth / minStep)) + 1, 5, 0, texelDepth);
    };
    require(visibility({.1f, .1f}) == 1, "a texel on top of the field is lit");
    require(visibility({26.f / 64, .5f}) == 0, "a texel at the foot of the wall toward the light is shadowed");
    require(visibility({39.f / 64, .5f}) == 0, "the pit's far side is in the wall's shadow at a low light");
    const V2 steep{-.02f, 0};
    const float texelDepth = pit.sample({39.f / 64, .5f}).x, minStep = 1.f / 64;
    require(marchVisibility(pit, {39.f / 64 - steep.x * texelDepth, .5f, 0}, steep, minStep, 8, 80, 5, 0, texelDepth) ==
                1,
            "a high light reaches the pit's floor away from the wall");
  }

  // Soft self-shadows: a wall 0.6 high on a floor, and lights that pass over
  // its near edge. The added light reaches `added` degrees below the light's
  // own direction, so the part of it that clears the edge is known.
  {
    Field wall = makeField(256, 0);
    for (uint32_t y = 0; y < 256; ++y)
      for (uint32_t x = 0; x < 256; ++x)
        wall.height[size_t(y) * 256 + x] = x >= 128 && x < 160 ? 153.f / 255 : 0.f;
    wall.cones = false;
    const float parallax = .2f, toDegrees = 57.29578f; // UV per unit of depth
    float worst = 0, average = 0;
    int count = 0;
    for (const float added : {3.f, 8.f}) {
      const float softness = std::tan(added / toDegrees);
      for (const float distance : {.05f, .1f, .2f, .3f}) {
        // The filter widens the edge by half a texel; the ray meets its top.
        const V2 texel{.5f - distance, .5f};
        const float edge = std::atan2(.6f, (distance + .5f / 256) / parallax) * toDegrees;
        for (float above = -2; above <= added + 4; above += .5f) {
          const float light = edge + above, cot = 1 / std::tan(light / toDegrees);
          const V2 dirUv{-cot * parallax, 0};
          const float minStep = 1.f / 512;
          const auto lit = [&](float tangent) {
            return marchVisibility(wall, {texel.x - dirUv.x, texel.y, 0}, dirUv, minStep, 0, 600, 5, 0, 1,
                                   tangent > 0 ? penumbraOf(tangent, cot) : 0.f);
          };
          const float hard = lit(0), soft = lit(softness);
          require(soft <= hard, "the softness only darkens");
          if (above < -.5f)
            require(soft == 0, "the wall's own shadow stays dark");
          if (above > added + 2)
            require(soft == 1, "a light well clear of the edge stays whole");
          const float error = std::fabs(soft - clamp01(above / added));
          if (light <= 60) {
            worst = std::max(worst, error);
            average += error;
            ++count;
          }
        }
      }
    }
    std::printf("  soft shadows against the angle that clears the edge: %.3f off on average, %.3f at most (%d)\n",
                average / float(count), worst, count);
    require(average / float(count) < .04f && worst < .25f, "the penumbra is as wide as the angle asked for");
    // The least width: a pixel wider than the penumbra.
    require(softTerm(.05f, .5f, .01f, 0, .1f) == .5f && softTerm(.05f, .015f, .01f, 0, .1f) == 1,
            "a wide pixel widens the penumbra, but not in the texel's own surroundings");
  }

  // The distance fade.
  {
    require(fade(1, .5f, 1, 0, 7) == 1, "off by default");
    require(fade(8, 1, 1, 8, 4) == 1 && fade(6, 1, 1, 8, 4) == .5f && fade(4, 1, 1, 8, 4) == 0,
            "the relief is whole at the start, half between and flat at the end");
    require(fade(1, .1f, 1, 8, 4) == 1 && fade(1, 1, 1, 8, 4) == 0, "views along the surface keep it longer");
    float last = 1;
    for (float pixel = .1f; pixel < 10; pixel *= 1.02f) {
      const float now = fade(8, .7f, pixel, 8, 4);
      require(now <= last && last - now < .06f, "it falls evenly with distance");
      last = now;
    }
  }

  // The normal map on the relief's walls.
  {
    const auto flat = [](V2) { return V3{0, 0, 1}; };
    const auto dot = [](V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const V3 up{0, 0, 1};
    const V3 level = wallNormal({0, 0}, 1, {1, 1}, {.3f, .4f}, .5f, up, flat);
    require(level.x == 0 && level.y == 0 && level.z == 1, "level relief keeps its normal");
    float before = 1;
    for (float slope = .25f; slope < 40; slope *= 2) {
      const float length = std::sqrt(1 + slope * slope);
      const V3 truth{slope / length, 0, 1 / length};
      const V3 n = wallNormal({slope, 0}, 1, {1, 1}, {.3f, .4f}, .5f, up, flat);
      require(dot(n, truth) > dot(up, truth) && n.y == 0 && n.z < before, "a wall turns towards where it faces");
      before = n.z;
    }
    // A steep wall facing u: the map is read along v and up the wall, by the
    // same world length either way, whatever the texture's stretch.
    std::vector<V2> read;
    const auto record = [&](V2 uv) {
      read.push_back(uv);
      return V3{0, 0, 1};
    };
    wallNormal({1000, 0}, 2, {8, 4}, {.3f, .4f}, .25f, up, record);
    wallNormal({1000, 0}, 2, {8, 4}, {.3f, .5f}, .75f, up, record);
    require(read.size() == 2 && std::fabs((read[1].x - read[0].x) * 4 - .4f) < 1e-5f &&
                std::fabs((read[0].y - read[1].y) * 4 - 1) < 1e-5f,
            "the wall's texture has its own scale");
    // Depth growing with u: the wall faces +u, with height as the third axis.
    require(wallNormal({5, 0}, 1, {1, 1}, {}, 0, up, flat).x > 0 &&
                wallNormal({0, -5}, 1, {1, 1}, {}, 0, up, flat).y < 0,
            "walls face down the relief");
  }

  // Depth offset (reliefDepthOffset): a hit below the mesh is farther.
  {
    const float worldPerDepth = 2, meshDepth = .5f, viewZ = .5f, frameLength = 1;
    auto offset = [&](float hitDepth) { return (hitDepth - meshDepth) * worldPerDepth / (viewZ * frameLength); };
    require(offset(.75f) == 1 && offset(.25f) == -1 && offset(.5f) == 0, "the depth offset follows the march depth");
    auto shift = [](float t, float o) { return std::max(t + o, .5f * t) - t; };
    require(shift(10, 3) == 3 && shift(10, -8) == -5, "guides move to t + offset, never nearer than t / 2");
  }

  // The G-buffer record.
  {
    const Record r = pack({.25f, -3.5f}, 0xabcdef, 0x2fffff, true, false, -1.5f);
    float u, v;
    std::memcpy(&u, &r.x, 4);
    std::memcpy(&v, &r.y, 4);
    require(u == .25f && v == -3.5f && (r.z & 0xffffffu) == 0xabcdef && (r.z >> 24 & 3u) == 1u &&
                recordSurface(r) == 0x2fffff && halfValue(r.w >> 16) == -1.5f,
            "the record round-trips");
    const Record none = pack({1, 1}, 0x1000000, 0, false, false, 0);
    require(!none.x && !none.y && !none.z && !none.w, "a triangle past 2^24 writes no record");
    const Record big = pack({1, 1}, 0, 0x3fffff, false, false, 0);
    require(!big.z && !big.w, "a surface past 2^22 - 1 writes no record");
    const Record zero = pack({0, 0}, 0, 0, false, false, 0);
    require(zero.w != 0, "a record of surface 0, triangle 0 at UV 0 is still recorded");
  }
  std::puts("SCCR layer 1 march passed");
  return 0;
}
