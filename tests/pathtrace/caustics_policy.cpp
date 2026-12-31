// Which shapes bend the sun, and how its rays are shared out.
#include "pathtrace/caustics_policy.h"
#include "scene/caustic_body.h"

#include <cstdio>
#include <set>
#include <stdexcept>

using namespace remix;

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
    in.causticKinds = trace::InstanceInput::causticBends | trace::InstanceInput::causticReflects;
    for (float &side : in.causticBounds)
      side *= radius;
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
  auto copy = ball;
  copy.indices.resize(copy.indices.size() / 2);
  require(!scene::causticBody(copy).solid, "A copied surface kept the original's shape");

  // Where the rays start. The sun straight down, the eye at the origin looking along x.
  using trace::InstanceInput;
  const float down[3] = {0, 0, -1}, eye[3] = {}, ahead[3] = {1, 0, 0};
  const trace::CausticWindow window(down, eye, ahead, 1);
  trace::CausticSides sides;
  std::vector<trace::CausticCaster> casters;
  const auto share = [&](const std::vector<InstanceInput> &inputs, bool parted, bool reflected,
                         const trace::CausticWindow &from) {
    std::vector<trace::CausticBody> bodies;
    for (const auto &in : inputs)
      bodies.push_back(trace::causticBounds(in));
    return trace::causticCasters(bodies, from, trace::causticRays(1), parted, reflected, casters, sides);
  };
  const auto count = [&](uint64_t id) {
    uint32_t rays = 0;
    for (const auto &c : casters)
      if (c.range[0] == id * 10)
        rays += c.rays[1] * c.rays[2];
    return rays;
  };
  std::vector<InstanceInput> inputs;
  for (uint64_t i = 1; i <= 300; ++i)
    inputs.push_back(body(i, .1f * float(i), .1f));
  uint32_t rays = share(inputs, false, true, window);
  for (uint64_t i = 1; i <= 300; ++i)
    require(count(i) >= 32, "A body among many is left out");
  require(rays <= trace::causticRays(1) * 3 / 2, "More rays than there is room for");
  uint32_t next = 0;
  for (const auto &c : casters) {
    require(c.rays[0] == next && c.rays[1] >= 4 && c.rays[2] >= 4, "The bodies' rays do not follow one another");
    next += c.rays[1] * c.rays[2];
  }
  require(next == rays, "Rays without a body");
  // Its rays do not depend on which bodies come before it.
  const uint32_t alone = count(7);
  std::reverse(inputs.begin(), inputs.end());
  share(inputs, false, true, window);
  require(count(7) == alone, "A body's rays depend on its place in the list");
  // A pool leaves a bottle enough.
  inputs = {body(1, 4, .05f), body(2, 10, 20)};
  sides.clear();
  share(inputs, false, true, window);
  require(count(1) >= 256 && count(2) > 60000, "A pool takes the bottle's rays");
  // Kinds: colours apart, reflections off, metal.
  const auto kinds = [&] {
    uint32_t found = 0;
    for (const auto &c : casters)
      found |= 1u << c.rays[3];
    return found;
  };
  inputs = {body(1, 4)};
  share(inputs, true, true, window);
  require(kinds() == (1u << 0 | 1u << 1 | 1u << 2 | 1u << 7),
          "The colours and the reflection have no grids of their own");
  share(inputs, false, false, window);
  require(kinds() == 1u << 3, "Reflections are traced while off");
  inputs[0].causticKinds = InstanceInput::causticReflects | InstanceInput::causticOnce;
  share(inputs, true, true, window);
  require(kinds() == 1u << 15, "Metal is traced as glass");
  inputs = {body(1, 500)};
  require(share(inputs, false, true, window) == 0 && casters.empty(), "A body outside the window has rays");

  // A lake: most rays go where its light lands in view, 45 degrees to each side of x, ...
  InstanceInput lake = body(3, 0, 30);
  lake.causticBounds = {-30, -30, -2, 30, 30, -2};
  inputs = {lake};
  const float clip[16] = {0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
  auto facing = window;
  facing.view(clip);
  sides.clear();
  share(inputs, false, false, facing);
  double seen = 0, all = 0;
  // ... and stay where they are in the world while the camera moves on.
  using Place = std::array<double, 3>;
  const auto places = [&](const trace::CausticWindow &from) {
    std::set<Place> found;
    for (const auto &c : casters)
      if (c.rays[1] > 8)
        found.insert({std::round((c.area[0] + from.center[0]) * 1024), std::round((c.area[1] + from.center[1]) * 1024),
                      double(c.rays[1])});
    return found;
  };
  for (const auto &c : casters) {
    const double u = c.area[0] + .5 * c.area[2] + facing.center[0], v = c.area[1] + .5 * c.area[3] + facing.center[1];
    const double x = u * facing.u[0] + v * facing.v[0];
    all += c.rays[1] * c.rays[2];
    seen += x > -1 ? c.rays[1] * c.rays[2] : 0;
  }
  require(seen > .9 * all, "A lake's rays go where nobody looks");
  auto before = places(facing);
  require(before.size() > 20, "A lake is not cut into tiles");
  double kept = 0, total = 0;
  for (int step = 1; step <= 40; ++step) {
    const float moved[3] = {.02f * float(step), .01f * float(step), 0};
    trace::CausticWindow there(down, moved, ahead, 1);
    float shifted[16];
    std::copy_n(clip, 16, shifted);
    shifted[15] = -moved[0]; // w = x - the eye's
    shifted[12] = -moved[1];
    there.view(shifted);
    share(inputs, false, false, there);
    const auto now = places(there);
    for (const auto &place : now)
      kept += before.count(place);
    total += double(now.size());
    before = now;
  }
  std::printf("lake: %.3f of the rays in front, %.3f of the tiles stay from frame to frame\n", seen / all,
              kept / total);
  require(kept > .95 * total, "The rays move with the camera");
  std::puts("Caustic rays passed");
  return 0;
} catch (const std::exception &error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
