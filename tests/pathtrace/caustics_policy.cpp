// Which glass bodies the sun's caustic maps take, and which tiles are traced.
#include "pathtrace/caustics_policy.h"
#include "scene/caustic_body.h"

#include <cstdio>
#include <stdexcept>

using namespace remix;
using trace::CausticTile;

namespace {
  void require(bool condition, const char *message) {
    if (!condition)
      throw std::runtime_error(message);
  }
  // Each triangle with vertices of its own, as split by UVs or flat normals.
  void triangle(scene::Surface &s, std::array<std::array<float, 3>, 3> p) {
    for (const auto &q : p) {
      scene::Vertex v{};
      std::copy(q.begin(), q.end(), v.position);
      s.indices.push_back(uint32_t(s.vertices.size()));
      s.vertices.push_back(v);
    }
  }
  scene::Surface sphere(int rings, bool open = false) {
    scene::Surface s;
    const int around = rings * 2;
    auto at = [&](int i, int j) {
      const float a = float(i) * 3.14159265f / float(rings), b = float(j % around) * 6.2831853f / float(around);
      const float r = i == 0 || i == rings ? 0 : std::sin(a);
      return std::array<float, 3>{r * std::cos(b), r * std::sin(b), std::cos(a)};
    };
    for (int i = 0; i < (open ? rings / 2 : rings); ++i)
      for (int j = 0; j < around; ++j) {
        triangle(s, {at(i, j), at(i + 1, j), at(i + 1, j + 1)});
        triangle(s, {at(i, j), at(i + 1, j + 1), at(i, j + 1)});
      }
    return s;
  }
  scene::Surface box(float x, float y, float z) {
    scene::Surface s;
    for (int axis = 0; axis < 3; ++axis)
      for (int side = 0; side < 2; ++side) {
        auto at = [&](int a, int b) {
          std::array<float, 3> p{};
          p[axis] = float(side);
          p[(axis + 1) % 3] = float(a);
          p[(axis + 2) % 3] = float(b);
          return std::array<float, 3>{p[0] * x, p[1] * y, p[2] * z};
        };
        triangle(s, {at(0, 0), at(1, 0), at(1, 1)});
        triangle(s, {at(0, 0), at(1, 1), at(0, 1)});
      }
    return s;
  }
  trace::InstanceInput body(uint64_t id, float x, float radius = 1) {
    trace::InstanceInput in;
    in.id = id;
    in.customIndex = uint32_t(id) * 10;
    in.causticSurfaces = 1;
    in.causticBounds = {-1, -1, -1, 1, 1, 1};
    in.causticRadius = radius;
    in.model[12] = x;
    return in;
  }
} // namespace

int main() try {
  const auto ball = sphere(12);
  require(scene::causticBody(ball).focuses() && std::abs(scene::causticBody(ball).radius - 1) < 1e-3f,
          "A ball is a body");
  for (int rings : {12, 60}) // (the finer, the fewer of its edges are open)
    require(!scene::causticBody(sphere(rings, true)).solid && scene::causticBody(sphere(rings, true)).radius > 0,
            "A bowl without thickness is not a sheet");
  auto twin = sphere(12, true);
  const auto once = twin.indices;
  for (size_t i = 0; i < once.size(); i += 3)
    twin.indices.insert(twin.indices.end(), {once[i], once[i + 2], once[i + 1]});
  require(!scene::causticBody(twin).solid, "A sheet drawn from both sides is not a sheet");
  auto shell = sphere(12, true);
  const auto outer = shell;
  for (const uint32_t i : outer.indices) {
    auto v = outer.vertices[i];
    for (float &x : v.position)
      x *= .95f;
    shell.indices.push_back(uint32_t(shell.vertices.size()));
    shell.vertices.push_back(v);
  }
  require(scene::causticBody(shell).focuses(), "A bowl whose wall is open at its rim has no inside");
  scene::Surface holed = sphere(12);
  holed.indices.resize(holed.indices.size() - 9);
  require(scene::causticBody(holed).focuses(), "A ball with a small hole is not solid");
  require(scene::causticBody(box(1, 1, 1)).focuses(), "A glass block is a body");
  require(scene::causticBody(box(1, 1, .02f)).pane && !scene::causticBody(box(1, 1, .02f)).focuses(),
          "A pane bends light");
  require(scene::causticBody(ball).round > .97f && scene::causticBody(box(1, 1, 1)).round == 0,
          "A ball is round, a block is not");
  auto copy = ball;
  copy.indices.resize(copy.indices.size() / 2);
  require(!scene::causticBody(copy).solid, "A copied surface kept the original's shape");

  std::array<CausticTile, CausticTile::limit> tiles;
  const float eye[3] = {};
  std::vector<trace::InstanceInput> inputs;
  for (uint64_t i = 1; i <= 20; ++i)
    inputs.push_back(body(i, 10.f * float(i)));
  inputs.push_back(body(50, 5, 100)); // too large
  inputs.push_back(body(51, 5000));   // too far
  auto select = [&] {
    std::vector<trace::CausticCandidate> candidates;
    for (const auto &in : inputs)
      candidates.push_back(trace::causticCandidate(in));
    trace::selectCausticTiles(candidates, eye, 10, 1000, tiles);
  };
  auto find = [&](uint64_t id) {
    for (size_t i = 0; i < tiles.size(); ++i)
      if (tiles[i].used && tiles[i].id == id)
        return int(i);
    return -1;
  };
  select();
  for (uint64_t i = 1; i <= 16; ++i)
    require(find(i) >= 0, "A near body has no tile");
  require(find(17) < 0 && find(50) < 0 && find(51) < 0, "A far or oversized body took a tile");
  auto work = trace::causticUpdates(tiles);
  require(work.size() == CausticTile::updates, "New tiles are not traced at the budget");
  require(trace::causticGrid(tiles, work) == trace::CausticBudget{}.denseGrid / 2,
          "New tiles do not share the dense grid's rays");

  for (auto &t : tiles)
    t.samples = CausticTile::history;
  require(trace::causticUpdates(tiles).size() == 1, "Settled tiles are traced more than one a frame");
  require(trace::causticGrid(tiles, trace::causticUpdates(tiles)) == trace::CausticBudget{}.grid,
          "A settled tile is traced densely");
  const int first = find(1), last = find(16);
  // 17 comes slightly nearer than 16: not by enough to take its tile.
  inputs[16].model[12] = 150;
  inputs[0].model[12] = 10.5f;
  select();
  require(find(16) == last && find(17) < 0, "Tiles swap between bodies of like size");
  require(find(1) == first && tiles[first].samples == CausticTile::changedHistory, "A moved body kept its history");
  work = trace::causticUpdates(tiles);
  require(work.size() == 1 && work[0] == uint32_t(first), "The moved body is not traced first");
  require(trace::causticGrid(tiles, work) == trace::CausticBudget{}.denseGrid, "A moving body is traced sparsely");
  inputs[16].model[12] = 90;
  inputs[0].model[12] = 14;
  select();
  require(find(17) == last && find(16) < 0 && tiles[last].samples == 0, "A much nearer body got no fresh tile");
  require(tiles[first].samples == 0, "A body that jumped kept its history");
  for (auto &in : inputs)
    in.caustic = trace::InstanceInput::Caustic::Metal;
  std::array<CausticTile, CausticTile::mirrorLimit> mirrors;
  std::vector<trace::CausticCandidate> metal;
  for (const auto &in : inputs)
    metal.push_back(trace::causticCandidate(in));
  trace::selectCausticTiles(metal, eye, 10, 1000, mirrors, 4);
  require(std::count_if(mirrors.begin(), mirrors.end(),
                        [](const auto &t) { return t.used && t.kind == trace::InstanceInput::Caustic::Metal; }) == 4,
          "Metal bodies take more tiles than their budget");
  inputs.clear();
  select();
  require(trace::causticUpdates(tiles).empty(), "Tiles without bodies are traced");
  std::puts("Caustic map selection passed");
  return 0;
} catch (const std::exception &error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
