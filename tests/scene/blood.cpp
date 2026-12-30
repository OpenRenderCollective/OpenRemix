// Blood: a hit's splash, its drops over the still surfaces around it, the
// tiles they lie on, and which of those make way.
#include "scene/blood.h"
#include "scene/resources.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

using remix::NativeResources;
using namespace remix::scene;

namespace {
  constexpr float metersPerUnit = .01905f;
  void require(bool condition, const char *what) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", what);
      std::exit(1);
    }
  }
  // A square of `half` a side around a point, across two axes.
  void quad(Surface &surface, std::array<float, 3> at, int a, int b, float half) {
    const auto base = uint32_t(surface.vertices.size());
    for (int i = 0; i < 4; ++i) {
      Vertex v{};
      std::copy(at.begin(), at.end(), v.position);
      v.position[a] += i == 1 || i == 2 ? half : -half;
      v.position[b] += i >= 2 ? half : -half;
      surface.vertices.push_back(v);
    }
    for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
      surface.indices.push_back(base + i);
  }
  Draw still(std::shared_ptr<Surface> surface) {
    Draw draw;
    draw.mesh = std::make_shared<Mesh>();
    draw.mesh->surfaces.push_back(surface);
    draw.surface = surface;
    draw.material = std::make_shared<Material>();
    draw.classification = 0;
    return draw;
  }
  // Updates until the hits' flights are over (they run on threads), `at` on.
  BloodFrame settle(BloodPatches &blood, NativeResources &resources, const Draw &scene,
                    const std::vector<Splatter> &splatters, BloodSettings settings, double at) {
    BloodFrame frame;
    auto hits = splatters;
    for (int i = 0; i < 60; ++i) {
      resources.finishFrame();
      resources.addDraw(scene);
      for (auto &h : hits)
        h.scene = bloodScene(resources);
      frame = blood.update(resources, hits, settings, at + i * .05, 2, metersPerUnit);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    return frame;
  }
  Splatter hit(uint64_t serial, std::array<float, 3> at, std::array<float, 3> normal) {
    Splatter s;
    s.serial = serial;
    s.seed = uint32_t(serial) * 77;
    std::copy(at.begin(), at.end(), s.position);
    std::copy(normal.begin(), normal.end(), s.normal);
    for (int k = 0; k < 3; ++k)
      s.origin[k] = at[k] + normal[k] * 60 + (k == 1 ? 20 : 0);
    s.thin[0] = .2f;
    return s;
  }
} // namespace

int main() {
  {
    // The same seed, the same splash; as wide as the game's decal.
    const float way[2] = {1, 0};
    const auto a = bloodPattern(5, way, .7f, 1, 1), b = bloodPattern(5, way, .7f, 1, 1);
    require(a.size() == b.size() && a.size() > 300 && a[7].x == b[7].x, "A splash is not its seed's");
    size_t close = 0;
    for (const auto &d : a)
      close += std::hypot(d.x, d.y) < 330;
    require(close > a.size() * 7 / 10, "A splash does not keep to its size");
    require(bloodPattern(5, way, .7f, 1, .3f).size() < a.size() * 6 / 10, "Less blood was not less");
  }
  // A wall (x = 0, facing +x) on a floor (z = 0).
  auto surface = std::make_shared<Surface>();
  quad(*surface, {0, 0, 200}, 1, 2, 200);
  quad(*surface, {200, 0, 0}, 0, 1, 200);
  const Draw scene = still(surface);
  {
    NativeResources resources;
    BloodPatches blood;
    const std::vector<Splatter> splatters = {hit(1, {0, 0, 20}, {1, 0, 0})};
    const auto frame = settle(blood, resources, scene, splatters, {}, 1);
    require(!frame.tiles.empty(), "A hit on a wall left no blood");
    require(!frame.landings.empty(), "No drop landed");
    int wall = 0, floor = 0, decals = 0;
    for (const auto &tile : frame.tiles)
      ++(tile.down[1] > .9f ? wall : floor);
    require(wall && floor, "The splash did not reach both the wall and the floor below it");
    for (const auto &draw : resources.draws())
      if (draw.decal) {
        ++decals;
        require(draw.blend.enabled && draw.material->pbr && draw.material->texture->gpuWritten &&
                    draw.material->filter && draw.surface->indices.size() >= 3,
                "A tile is not drawn as a decal");
        for (const auto &v : draw.surface->vertices) {
          require(v.uv[0] > .01f && v.uv[0] < .99f && v.uv[1] > .01f && v.uv[1] < .99f, "A tile draws its rim");
          require(std::fabs(v.position[0]) < .2f || std::fabs(v.position[2]) < .2f, "A tile left its surface");
          require(v.position[2] > -.3f && v.position[0] > -.3f, "A tile hangs past the scene's edge");
        }
      }
    require(decals == int(frame.tiles.size()), "Not every tile is drawn");
    // Taken landings are not handed over again; a clearing takes everything.
    blood.taken = frame.landings.back().number;
    resources.finishFrame();
    require(blood.update(resources, splatters, {}, 9, 2, metersPerUnit).landings.empty(), "A drop landed twice");
    auto cleared = splatters;
    cleared.push_back({});
    cleared.back().serial = 2;
    cleared.back().clear = true;
    resources.finishFrame();
    require(blood.update(resources, cleared, {}, 9.1, 2, metersPerUnit).tiles.empty(), "Clearing left blood");
  }
  {
    // A run goes on: into the tiles below, and at the wall's foot onto the floor.
    NativeResources resources;
    BloodPatches blood;
    const std::vector<Splatter> splatters = {hit(1, {0, 0, 75}, {1, 0, 0})};
    auto frame = settle(blood, resources, scene, splatters, {}, 1);
    const auto next = [&] {
      resources.finishFrame();
      resources.addDraw(scene);
      frame = blood.update(resources, splatters, {}, 5, 2, metersPerUnit);
    };
    const auto footed = [&]() -> const BloodTile * {
      for (const auto &t : frame.tiles)
        if (t.foot[2] < t.foot[3])
          return &t;
      return nullptr;
    };
    for (int i = 0; i < 12 && !footed(); ++i) {
      std::vector<BloodReport> reports;
      for (const auto &t : frame.tiles)
        reports.push_back({t.serial, 1, 8, ~0u, 0});
      blood.report(reports);
      next();
    }
    const auto *wall = footed();
    require(wall, "No tile of the wall reaches its foot");
    require(wall->foot[2] <= 4 && wall->foot[3] >= 252 && std::fabs(wall->foot[0] - wall->foot[1]) < 1,
            "A level floor is not where the wall ends");
    // The foot is at z = 0: the tile's rows, from its place on the plane.
    const float cell = .002f / metersPerUnit;
    require(std::fabs((wall->grain[1] + wall->foot[0]) * cell) < 2 * cell, "The wall ends elsewhere");
    const uint64_t serial = wall->serial;
    const uint64_t group = wall->group;
    blood.report({{serial, 1, 16, 100, 140}});
    next();
    int fed = 0;
    for (const auto &t : frame.tiles)
      for (const auto &f : t.feeds) {
        ++fed;
        require(f.tile == serial && t.group == group, "A floor's tile is fed by another");
        require(std::fabs(std::hypot(f.off[0], f.off[1]) - 1) < 1e-3f &&
                    std::fabs(f.off[0] * f.column[0] + f.off[1] * f.column[1]) < 1e-3f,
                "A floor's cells do not lie before the wall");
        // The cell at column 120, half a cell off the wall, is inside its tile or beside it.
        const float a = 120 - f.column[2], b = .5f - f.off[2];
        const float x = a * f.column[0] + b * f.off[0], y = a * f.column[1] + b * f.off[1];
        require(x > -140 && x < 400 && y > -140 && y < 400, "A run's place on the floor is far from the tile");
      }
    require(fed > 0, "Nothing of the run got onto the floor");
  }
  {
    // A canvas: at once, without a decal of its own, turning with its host.
    NativeResources resources;
    BloodPatches blood;
    Splatter s = hit(1, {0, 0, 0}, {0, 0, 1});
    s.canvas = bloodCanvas(1);
    require(s.canvas->material->filter && s.canvas->material->texture->gpuWritten, "A canvas has no smooth texture");
    s.position[0] = s.position[1] = .5f;
    s.radius = 8;
    s.canvas->down[0] = -.8f;
    auto frame = blood.update(resources, {s}, {}, 1, 2, metersPerUnit);
    require(frame.tiles.size() == 1 && frame.tiles[0].canvas && frame.landings.size() > 200 &&
                resources.draws().empty(),
            "A canvas was not painted at once");
    require(frame.tiles[0].down[0] == -.8f && frame.tiles[0].grain[2] == -1, "A canvas does not turn");
    Splatter again = s;
    again.serial = 2;
    frame = blood.update(resources, {s, again}, {}, 1.05, 2, metersPerUnit);
    require(frame.tiles.size() == 1 && frame.tiles[0].struck > 1, "A second splash is not on the same canvas");
    s.canvas->gone = true;
    require(blood.update(resources, {s, again}, {}, 1.1, 2, metersPerUnit).tiles.empty(), "A canvas outlived its host");
  }
  {
    // Nothing there: nothing placed.
    NativeResources resources;
    BloodPatches blood;
    require(settle(blood, resources, scene, {hit(1, {5000, 0, 20}, {1, 0, 0})}, {}, 1).tiles.empty(),
            "Blood hangs in the air");
  }
  {
    // Two hits on one place share tiles; past the limit the oldest go.
    NativeResources resources;
    BloodPatches blood;
    std::vector<Splatter> splatters = {hit(1, {200, 0, 0}, {0, 0, 1})};
    const auto once = settle(blood, resources, scene, splatters, {}, 1);
    splatters.push_back(hit(2, {200, 0, 0}, {0, 0, 1}));
    const auto twice = settle(blood, resources, scene, splatters, {}, 5);
    require(twice.tiles.size() < once.tiles.size() * 2, "Hits on one place do not share its tiles");
    for (uint64_t i = 3; i < 40; ++i)
      splatters.push_back(hit(i, {40 + float(i % 6) * 60, -150 + float(i / 6) * 50, 0}, {0, 0, 1}));
    BloodSettings few;
    few.tiles = 16;
    settle(blood, resources, scene, splatters, few, 9);
    const auto left = settle(blood, resources, scene, splatters, few, 20);
    require(left.tiles.size() <= 16, "Old blood did not make way");
    // A map's own stains, hundreds at once: never more than the limit and what
    // fades, and none of the blood there before goes.
    BloodPatches map;
    BloodSettings some;
    some.tiles = 32;
    std::vector<Splatter> stains = {hit(1000, {100, 0, 0}, {0, 0, 1})};
    const uint64_t fresh = settle(map, resources, scene, stains, some, 30).tiles.front().serial;
    size_t mostTiles = 0;
    for (uint64_t i = 0; i < 80; ++i) {
      stains.push_back(hit(1001 + i, {-150 + float(i % 10) * 40, -150 + float(i / 10) * 40, 0}, {0, 0, 1}));
      stains.back().settled = true;
      if (i % 8 == 7)
        mostTiles = std::max(mostTiles, settle(map, resources, scene, stains, some, 31 + double(i) * .01).tiles.size());
    }
    const auto full = settle(map, resources, scene, stains, some, 33).tiles;
    require(mostTiles <= 40 && full.size() <= 40, "A stained map passed the limit");
    require(std::any_of(full.begin(), full.end(), [&](const BloodTile &t) { return t.serial == fresh; }),
            "A map's stains pushed out fresh blood");
  }
  std::puts("blood: ok");
}
