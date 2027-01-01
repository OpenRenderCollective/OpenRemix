// Which shapes bend the sun, and how its rays are shared out.
#include "pathtrace/caustics_policy.h"
#include "scene/caustic_body.h"

#include <chrono>
#include <cstdio>
#include <cstring>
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
  const float down[3] = {0, 0, -1}, eye[3] = {};
  const trace::CausticWindow window(down, eye, 1);
  trace::CausticDetails details;
  std::vector<trace::CausticCaster> casters;
  const auto share = [&](const std::vector<InstanceInput> &inputs, bool parted, bool reflected,
                         const trace::CausticWindow &from) {
    std::vector<trace::CausticBody> bodies;
    for (const auto &in : inputs)
      bodies.push_back(trace::causticBounds(in));
    return trace::causticCasters(bodies, from, trace::causticRays(1), parted, reflected, casters, details);
  };
  const auto count = [&](uint64_t id) {
    uint32_t rays = 0;
    for (const auto &c : casters)
      if (c.range[0] == id * 10)
        rays += c.rays[1] * c.rays[1];
    return rays;
  };
  std::vector<InstanceInput> inputs;
  for (uint64_t i = 1; i <= 300; ++i)
    inputs.push_back(body(i, .1f * float(i), .1f));
  uint32_t rays = share(inputs, false, true, window);
  for (uint64_t i = 1; i <= 300; ++i)
    require(count(i) >= 32, "A body among many is left out");
  require(rays <= trace::causticRays(1) * 2, "More rays than there is room for");
  uint32_t next = 0;
  for (const auto &c : casters) {
    require(c.rays[0] == next && c.rays[1] >= 8, "The bodies' rays do not follow one another");
    next += c.rays[1] * c.rays[1];
  }
  require(next == rays, "Rays without a body");
  // Its rays do not depend on which bodies come before it.
  const uint32_t alone = count(7);
  std::reverse(inputs.begin(), inputs.end());
  details.clear();
  share(inputs, false, true, window);
  require(count(7) == alone, "A body's rays depend on its place in the list");
  // A pool leaves a bottle enough.
  inputs = {body(1, 4, .05f), body(2, 10, 20)};
  details.clear();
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
  require(kinds() == (1u << 0 | 1u << 1 | 1u << 2 | 1u << 15 | 1u << 20 | 1u << 21 | 1u << 22),
          "The colours and the reflections have no grids of their own");
  std::set<std::array<float, 3>> red, blue;
  for (const auto &c : casters)
    if (c.rays[3] == 0 || c.rays[3] == 2)
      (c.rays[3] ? blue : red).insert({c.area[0], c.area[1], c.area[2]});
  require(red == blue, "The colours do not start at the same places");
  share(inputs, false, false, window);
  require(kinds() == 1u << 3, "Reflections are traced while off");
  inputs[0].causticKinds = InstanceInput::causticReflects | InstanceInput::causticOnce;
  share(inputs, true, true, window);
  require(kinds() == 1u << 15, "Metal is traced as glass");
  // A body of moderate size has the same rays wherever the camera stands and looks.
  inputs = {body(1, 4), body(2, 6, 2)};
  details.clear();
  const auto world = [&](const trace::CausticWindow &from) {
    std::set<std::array<double, 4>> found;
    for (const auto &c : casters)
      if (c.range[0] == 10)
        found.insert({std::round((c.area[0] + from.center[0]) * 4096), std::round((c.area[1] + from.center[1]) * 4096),
                      double(c.rays[1]), double(c.rays[3])});
    return found;
  };
  share(inputs, true, true, window);
  const auto still = world(window);
  const float ahead[16] = {0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0},
              behind[16] = {0, 0, 0, -1, 1, 0, 0, 0, 0, 1};
  for (const float *look : {ahead, behind})
    for (int step = -3; step <= 3; ++step) {
      const float stands[3] = {float(step), .5f * float(step), 1};
      trace::CausticWindow there(down, stands, 1);
      there.view(look);
      share(inputs, true, true, there);
      require(world(there) == still, "A body's rays change with the camera");
    }
  inputs = {body(1, 500)};
  require(share(inputs, false, true, window) == 0 && casters.empty(), "A body outside the window has rays");

  // A lake: most rays go where its light lands in view, 45 degrees to each side of x, ...
  InstanceInput lake = body(3, 0, 42.5f);
  lake.causticBounds = {-30, -30, -2, 30, 30, -2};
  inputs = {lake};
  const float clip[16] = {0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
  auto facing = window;
  facing.view(clip);
  details.clear();
  share(inputs, false, false, facing);
  const auto level = [](const trace::CausticCaster &c) {
    float power;
    std::memcpy(&power, &c.rays[2], 4);
    return power;
  };
  // ... each place has rays of both spacings around the one due there (or a
  // hole would show), ...
  const auto covered = [&](const trace::CausticWindow &from) {
    float detail;
    std::memcpy(&detail, &casters.front().range[3], 4);
    for (int i = 0; i < 4000; ++i) {
      const std::array<float, 3> p{-29.0137f + 58.f * float(i % 63) / 62, -29.0171f + 58.f * float(i / 63) / 63, -2};
      const float away = std::hypot(p[0] - from.eye[0], p[1] - from.eye[1], p[2] - from.eye[2]);
      const float due = std::max(std::log2(detail * std::hypot(away, trace::causticNear)) +
                                     2.5f * std::clamp(trace::causticHidden(from, p, false), 0.f, 1.f),
                                 std::log2(.0015f));
      double at[2] = {-from.center[0], -from.center[1]};
      for (size_t k = 0; k < 3; ++k)
        at[0] += double(p[k]) * from.u[k], at[1] += double(p[k]) * from.v[k];
      float sum = 0;
      for (const auto &c : casters)
        if (at[0] >= c.area[0] && at[0] < c.area[0] + c.area[2] && at[1] >= c.area[1] && at[1] < c.area[1] + c.area[3])
          sum += std::max(1 - std::abs(due - level(c)), 0.f);
      if (std::abs(sum - 1) >= .01f)
        std::fprintf(stderr, "at %.1f %.1f: due 2^%.2f, sum %.3f, detail %.5f\n", p[0], p[1], due, sum, detail);
      require(std::abs(sum - 1) < .01f, "The two spacings do not add up to all the light");
    }
  };
  covered(facing);
  double worth = 0, traced = 0; // rays with a share, of all of them
  const auto useful = [&](const trace::CausticWindow &from) {
    float detail;
    std::memcpy(&detail, &casters.front().range[3], 4);
    for (const auto &c : casters)
      for (int i = 0; i < 64; ++i) {
        const double q[2] = {c.area[0] + from.center[0] + c.area[2] * (i % 8 + .5) / 8,
                             c.area[1] + from.center[1] + c.area[3] * (i / 8 + .5) / 8};
        std::array<float, 3> p{0, 0, -2};
        for (size_t k = 0; k < 2; ++k)
          p[k] = float(q[0] * from.u[k] + q[1] * from.v[k]);
        const float away = std::hypot(p[0] - from.eye[0], p[1] - from.eye[1], p[2] - from.eye[2]);
        const float due = std::log2(detail * std::hypot(away, trace::causticNear)) +
                          2.5f * std::clamp(trace::causticHidden(from, p, false), 0.f, 1.f);
        traced += c.rays[1] * c.rays[1];
        worth += std::abs(due - level(c)) < 1 ? c.rays[1] * c.rays[1] : 0;
      }
  };
  double seen = 0, all = 0;
  // ... and they stay where they are in the world while the camera moves on.
  using Place = std::array<double, 3>;
  const auto places = [&](const trace::CausticWindow &from) {
    std::set<Place> found;
    for (const auto &c : casters)
      found.insert({std::round((c.area[0] + from.center[0]) * 1024), std::round((c.area[1] + from.center[1]) * 1024),
                    double(level(c))});
    return found;
  };
  for (const auto &c : casters) {
    const double u = c.area[0] + .5 * c.area[2] + facing.center[0], v = c.area[1] + .5 * c.area[3] + facing.center[1];
    const double x = u * facing.u[0] + v * facing.v[0];
    all += c.rays[1] * c.rays[1];
    seen += x > -3 ? c.rays[1] * c.rays[1] : 0;
  }
  // They settle near what is due, and then change no more.
  for (int i = 0; i < 300; ++i)
    rays = share(inputs, false, false, facing);
  useful(facing);
  require(worth > .5 * traced, "Most rays have no share of the light");
  const auto settled = details;
  share(inputs, false, false, facing);
  require(settled == details, "The spacing never settles");
  const float due = .75f * float(trace::causticRays(1));
  require(float(rays) > .7f * due && float(rays) < 1.4f * due, "The rays settle far from what is due");
  auto before = places(facing);
  require(before.size() > 20, "A lake is not cut into tiles");
  double kept = 0, total = 0;
  float fastest = 0;
  for (int step = 1; step <= 40; ++step) {
    const float moved[3] = {.02f * float(step), .01f * float(step), 0};
    trace::CausticWindow there(down, moved, 1);
    float shifted[16];
    std::copy_n(clip, 16, shifted);
    shifted[15] = -moved[0]; // w = x - the eye's
    shifted[12] = -moved[1];
    there.view(shifted);
    const float was = details.begin()->second.detail;
    share(inputs, false, false, there);
    fastest = std::max(fastest, std::abs(std::log2(details.begin()->second.detail / was)));
    covered(there);
    const auto now = places(there);
    for (const auto &place : now)
      kept += before.count(place);
    total += double(now.size());
    before = now;
  }
  std::printf("lake: %u rays, %.3f in front, %.3f of the tiles stay from frame to frame, spacing by %.3f at most\n",
              rays, seen / all, kept / total, fastest);
  require(seen > .85 * all, "A lake's rays go where nobody looks");
  require(kept > .95 * total, "The rays move with the camera");
  require(fastest < .04f, "The spacing changes at once");
  // Lamps. Every direction in which a lamp meets a body has a tile, once (or a
  // hole or a seam would show), wherever the lamp is: beside, above or within.
  {
    std::vector<scene::LightEmitter> emitters(1);
    auto &bulb = emitters[0];
    bulb.positionRadius[3] = .05f;
    bulb.radiance[0] = bulb.radiance[1] = bulb.radiance[2] = 1000;
    bulb.directionCone[3] = -1;
    InstanceInput pool = body(4, 0, 12);
    pool.causticBounds = {-8, -8, -2, 8, 8, -2};
    const std::vector<InstanceInput> around = {body(1, 1, .3f), body(2, -2, 1), pool};
    std::vector<trace::CausticBody> bodies;
    for (const auto &in : around)
      bodies.push_back(trace::causticBounds(in));
    std::vector<trace::CausticLamp> lamps;
    trace::CausticDetails kept;
    float unit = 0;
    for (const auto &at : std::vector<std::array<float, 3>>{{0, 0, 0}, {1, .2f, 3}, {-2, 0, .3f}, {.4f, .4f, -1.9f}}) {
      std::copy(at.begin(), at.end(), bulb.positionRadius);
      trace::causticLamps(emitters, bodies, eye, 1, 1, 0, lamps, unit);
      require(lamps.size() == 1 && lamps[0].share == 1 && unit > 0, "A lamp beside glass is left out");
      casters.clear();
      kept.clear();
      const uint32_t used =
          trace::causticLampCasters(bodies, lamps, emitters, eye, 1, trace::causticRays(1), false, true, casters, kept);
      require(used > 1000 && used <= 2 * trace::causticRays(1), "A lamp has too few rays, or too many");
      for (int i = 0; i < 6000; ++i) {
        const float z = 1 - 2 * (float(i) + .5f) / 6000, turn = 2.39996323f * float(i), flat = std::sqrt(1 - z * z);
        const float d[3] = {flat * std::cos(turn), flat * std::sin(turn), z};
        for (const auto &b : bodies) {
          // (Its box, a little smaller.)
          float from = 0, to = 1e30f;
          for (int c = 0; c < 3; ++c) {
            const float half = std::hypot(b.half[0][c], b.half[1][c], b.half[2][c]) * .999f + 1e-5f;
            const float one = (b.center[c] - half - at[c]) / d[c], other = (b.center[c] + half - at[c]) / d[c];
            from = std::max(from, std::min(one, other)), to = std::min(to, std::max(one, other));
          }
          float shares = 0;
          for (const auto &c : casters) {
            if (c.range[0] != b.input->customIndex || (c.rays[3] & 31) != 3)
              continue;
            const auto f = trace::causticFace(c.rays[3] >> 24);
            float out = 0, u = 0, v = 0;
            for (size_t k = 0; k < 3; ++k)
              out += d[k] * f.out[k], u += d[k] * f.u[k], v += d[k] * f.v[k];
            if (out > 0 && std::abs(u) <= out && std::abs(v) <= out && u / out >= c.area[0] &&
                u / out < c.area[0] + c.area[2] && v / out >= c.area[1] && v / out < c.area[1] + c.area[2])
              shares += c.area[3];
          }
          require(from <= to ? std::abs(shares - 1) < .01f : shares < 1.01f, "A lamp's rays leave a hole, or overlap");
        }
      }
    }
    // Only the squares around the tiles that count are looked at, and every one of those is found.
    {
      const double low[2] = {-1, -.7}, high[2] = {.9, 1}, tile = 1. / 512;
      const auto within = [](int64_t x, int64_t y, double size) {
        return std::hypot((double(x) + .5) * size - .3, (double(y) + .5) * size - .2) < .05 + .7072 * size;
      };
      std::set<std::pair<int64_t, int64_t>> found, due;
      size_t asked = 0;
      trace::causticTiles(low, high, tile, [&](int64_t x, int64_t y, double size, bool one) {
        ++asked;
        const bool in = within(x, y, size);
        if (in && one)
          require(found.emplace(x, y).second, "A tile is found twice");
        return in;
      });
      for (int64_t y = int64_t(std::floor(low[1] / tile)); double(y) * tile < high[1]; ++y)
        for (int64_t x = int64_t(std::floor(low[0] / tile)); double(x) * tile < high[0]; ++x)
          if (within(x, y, tile))
            due.emplace(x, y);
      require(found == due && !due.empty(), "The search for tiles misses some");
      require(asked < 3 * due.size(), "The search for tiles looks at too many");
    }
    // A spotlight whose cone passes just beside glass costs next to nothing: it
    // once led to ever finer grids of which no tile met it, 100 ms a frame.
    {
      std::vector<scene::LightEmitter> spots(8, bulb);
      for (size_t i = 0; i < spots.size(); ++i) {
        const float at[3] = {.3f * float(i) - 1, 0, 3}, away[3] = {0, std::sin(.95f), -std::cos(.95f)};
        std::copy_n(at, 3, spots[i].positionRadius);
        std::copy_n(away, 3, spots[i].directionCone);
        spots[i].directionCone[3] = std::cos(.3f);
      }
      trace::causticLamps(spots, bodies, eye, 1, 1, 0, lamps, unit);
      require(!lamps.empty(), "No spotlight is near the glass");
      double best = 1e30;
      for (int run = 0; run < 5; ++run) {
        casters.clear();
        kept.clear();
        const auto begun = std::chrono::steady_clock::now();
        trace::causticLampCasters(bodies, lamps, spots, eye, 1, trace::causticRays(2), true, true, casters, kept);
        best =
            std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun).count());
      }
      std::printf("spotlights beside glass: %.2f ms\n", best);
      require(best < 20, "Lamps that pass glass by take the processor's time");
    }
    // More lamps than there is room for: none comes or goes at once as they grow brighter and dimmer.
    emitters.assign(24, bulb);
    std::vector<float> before(emitters.size());
    for (int step = 0; step < 400; ++step) {
      for (size_t i = 0; i < emitters.size(); ++i) {
        emitters[i].positionRadius[0] = float(i) * .1f;
        emitters[i].radiance[1] = 1000 * (1 + .9f * std::sin(.01f * float(step) * (1 + .1f * float(i)) + float(i)));
      }
      trace::causticLamps(emitters, bodies, eye, 1, 1, 0, lamps, unit);
      std::vector<float> now(emitters.size());
      for (const auto &l : lamps)
        now[l.emitter] = l.share;
      for (size_t i = 0; step && i < now.size(); ++i)
        require(std::abs(now[i] - before[i]) < .12f, "A lamp comes or goes at once");
      before = now;
    }
  }
  std::puts("Caustic rays passed");
  return 0;
} catch (const std::exception &error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
