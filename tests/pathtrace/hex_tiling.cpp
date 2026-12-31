// Hex tiling (docs/features/hex-tiling.md): the settings a surface record
// carries, and a C++ twin of the maths in hex_tiling.glsl.
#include "scene/hex_tiling.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

using namespace remix;

namespace {
  void require(bool ok, const char *what) {
    if (!ok) {
      std::fprintf(stderr, "%s\n", what);
      std::exit(1);
    }
  }
  constexpr float row = .8660254037844386f, least = 1.f / 256;
  struct Vec2 {
    float x, y;
  };
  uint32_t hash(uint32_t v) {
    v ^= v >> 16, v *= 0x21f0aaadu, v ^= v >> 15, v *= 0x735a2d97u, v ^= v >> 15;
    return v;
  }
  uint32_t combine(uint32_t h, uint32_t v) { return hash(h ^ (v + 0x9e3779b9u)); }
  Vec2 turn(Vec2 t, Vec2 v) { return {t.x * v.x - t.y * v.y, t.y * v.x + t.x * v.y}; }
  Vec2 turnBack(Vec2 t, Vec2 v) { return {t.x * v.x + t.y * v.y, t.x * v.y - t.y * v.x}; }
  struct Cells {
    float weight[3];
    int x, y;
    bool upper;
    float margin;
  };
  Cells cells(uint32_t settings, Vec2 uv) {
    const float per = float(settings & 0xffffu) / 2048, sharpness = float(settings >> 16 & 127u);
    const float y = uv.y * per / row, x = uv.x * per - .5f * y;
    const float bx = std::floor(x), by = std::floor(y), px = x - bx, py = y - by;
    Cells c{{}, int(bx), int(by), px + py >= 1, 0};
    float w[3] = {c.upper ? px + py - 1 : 1 - px - py, c.upper ? 1 - py : px, c.upper ? 1 - px : py};
    const float most = std::max({w[0], w[1], w[2]}), low = std::min({w[0], w[1], w[2]});
    const float middle = w[0] + w[1] + w[2] - most - low, shows = std::pow(least, 1 / sharpness);
    c.margin = std::max(shows * most - middle, 0.f) * row / (per * (1 + shows));
    float sum = 0;
    for (float &v : w)
      sum += v = std::pow(std::max(v / most, 0.f), sharpness);
    sum = 0;
    for (float &v : w)
      sum += v = v < least ? 0 : v;
    for (int i = 0; i < 3; ++i)
      c.weight[i] = w[i] / sum;
    return c;
  }
  std::pair<int, int> corner(const Cells &c, int i) {
    const bool both = i == 0 && c.upper;
    return {c.x + (i == 1 || both), c.y + (i == 2 || both)};
  }
  Vec2 read(uint32_t settings, std::pair<int, int> cell, Vec2 uv, Vec2 &t) {
    const float per = float(settings & 0xffffu) / 2048;
    const uint32_t h = combine(combine(0, uint32_t(cell.first)), uint32_t(cell.second));
    const float angle = settings & 1u << 29 ? float(hash(h) >> 8) * (6.2831853f / 16777216.f) : 0;
    t = {std::cos(angle), std::sin(angle)};
    const Vec2 from = {uv.x - (cell.first + .5f * cell.second) / per, uv.y - cell.second * row / per};
    const Vec2 r = turn(t, from);
    return {r.x + float(h & 0xffffu) / 65536, r.y + float(h >> 16) / 65536};
  }
  // A smooth periodic texture and its mean.
  float texture(Vec2 p) {
    return .5f + .25f * std::sin(6.2831853f * p.x) + .25f * std::cos(6.2831853f * (p.x + 2 * p.y));
  }
  float tiled(uint32_t settings, Vec2 uv) {
    const auto c = cells(settings, uv);
    float sum = 0;
    Vec2 t;
    for (int i = 0; i < 3; ++i)
      if (c.weight[i] > 0)
        sum += c.weight[i] * texture(read(settings, corner(c, i), uv, t));
    return sum;
  }

  void fields() {
    scene::Material m;
    require(scene::hexFields(m) == 0, "A plain material is not hex tiled");
    m.hexTiling = {.5f, 16, 32, false};
    const uint32_t on = scene::hexFields(m);
    require((on & 0xffffu) == 4096 && (on >> 16 & 127u) == 16 && (on >> 24 & 31u) == 16 && !(on >> 29),
            "Packed settings");
    m.hexTiling.rotate = true;
    require((scene::hexFields(m) ^ on) == 1u << 29, "Turned cells");
    // The word travels as a float through Forward+'s material record.
    m.hexTiling = {.01f, 1000, 1000, true};
    float bits;
    const uint32_t most = scene::hexFields(m);
    std::memcpy(&bits, &most, 4);
    require(std::isnormal(bits) && (most >> 16 & 127u) == 64, "The packed word is a normal float");
    m.hexTiling = {16, 1, 0, false};
    const uint32_t small = scene::hexFields(m);
    std::memcpy(&bits, &small, 4);
    require(std::isnormal(bits) && (small & 0xffffu) == 128, "The smallest packed word is a normal float");
    m.transmission = true;
    require(scene::hexFields(m) >> 30 == 1, "A water body tiles its normal map alone");
    // Water is a blended draw all the same; a cutout, a pane of paint and a
    // blended sheet are not tiled.
    require(scene::hexShown(7, false, false, false) && scene::hexShown(7, true, false, true) &&
                !scene::hexShown(7, true, false, false) && !scene::hexShown(6, false, false, false) &&
                !scene::hexShown(7, false, true, false),
            "Which surfaces show their cells");
    const auto off = [&](auto change, const char *what) {
      scene::Material other;
      other.hexTiling.cellSize = .5f;
      require(scene::hexFields(other) != 0, "On");
      change(other);
      require(scene::hexFields(other) == 0, what);
    };
    off([](auto &o) { o.wrapU = 0; }, "Not a clamped texture");
    off([](auto &o) { o.wrapV = 2; }, "Not a mirrored texture");
    off([](auto &o) { o.columns = 4; }, "Not a sprite sheet");
    off([](auto &o) { o.emissionTexture = std::make_shared<scene::Texture>(); }, "Not beside an emissive map");
  }

  void maths() {
    scene::Material m;
    m.hexTiling = {.5f, 16, 0, true};
    const uint32_t settings = scene::hexFields(m);
    double mean = 0, plain = 0, repeats = 0;
    int single = 0, count = 0;
    for (int j = 0; j < 400; ++j)
      for (int i = 0; i < 400; ++i) {
        const Vec2 uv = {i * .0531f - 9, j * .0471f - 7};
        const auto c = cells(settings, uv);
        float sum = 0;
        for (float w : c.weight)
          sum += w;
        require(std::fabs(sum - 1) < 1e-5f, "Weights sum to one");
        single += c.margin > 0;
        // Within the margin only the one cell shows.
        if (c.margin > 0) {
          const float a = float(i * 7 + j) * .37f;
          const auto near =
              cells(settings, {uv.x + std::cos(a) * c.margin * .98f, uv.y + std::sin(a) * c.margin * .98f});
          int shown = 0, here = 0, there = 0;
          for (int k = 0; k < 3; ++k) {
            shown += near.weight[k] > 0;
            here = c.weight[k] > 0 ? k : here;
            there = near.weight[k] > 0 ? k : there;
          }
          require(shown == 1 && corner(c, here) == corner(near, there), "The margin holds one cell");
        }
        const float v = tiled(settings, uv);
        mean += v, plain += texture(uv), ++count;
        // Continuous, also over the grid's edges.
        require(std::fabs(tiled(settings, {uv.x + 1e-4f, uv.y + 1e-4f}) - v) < .02f, "No jump between cells");
        repeats += std::fabs(tiled(settings, {uv.x + 1, uv.y}) - v);
      }
    require(std::fabs(mean / count - plain / count) < .02, "The mean stays");
    require(repeats / count > .1, "One repeat on, another picture");
    require(single > count / 2, "Most points read one cell");
    // A tangent-space vector read in a turned cell comes back to the surface's
    // frame: the gradient of the turned texture's height, against differences.
    for (int i = 0; i < 200; ++i) {
      const Vec2 uv = {i * .0731f, i * .0417f};
      const std::pair<int, int> cell{i % 13 - 6, i % 7 - 3};
      const auto height = [&](Vec2 at) {
        Vec2 t;
        return texture(read(settings, cell, at, t));
      };
      Vec2 t;
      const Vec2 at = read(settings, cell, uv, t);
      constexpr float e = 1e-3f;
      const Vec2 inside = {(texture({at.x + e, at.y}) - texture({at.x - e, at.y})) / (2 * e),
                           (texture({at.x, at.y + e}) - texture({at.x, at.y - e})) / (2 * e)};
      const Vec2 back = turnBack(t, inside);
      require(std::fabs(back.x - (height({uv.x + e, uv.y}) - height({uv.x - e, uv.y})) / (2 * e)) < .02f &&
                  std::fabs(back.y - (height({uv.x, uv.y + e}) - height({uv.x, uv.y - e})) / (2 * e)) < .02f,
              "A turned cell's normal is turned back");
    }
  }
} // namespace

int main() {
  fields();
  maths();
  std::puts("Hex tiling passed");
}
