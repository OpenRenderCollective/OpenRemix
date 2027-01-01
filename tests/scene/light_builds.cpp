#include "scene/emission.h"
#include "scene/light_bvh.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>

// Scenes of very many glowing triangles: joining them keeps the light, and a
// light tree whose builds run on another thread is the tree of the same lights.
namespace {
  using namespace remix::scene;
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  using Color = std::array<double, 3>;
  Color power(const std::vector<SphereLight> &lights) {
    Color sum{};
    for (const auto &light : lights) {
      const float *p = light.corners[0];
      const double a[3] = {light.corners[1][0] - p[0], light.corners[1][1] - p[1], light.corners[1][2] - p[2]},
                   b[3] = {light.corners[2][0] - p[0], light.corners[2][1] - p[1], light.corners[2][2] - p[2]};
      const double x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
      for (unsigned c = 0; c < 3; ++c)
        sum[c] += .5 * std::sqrt(x * x + y * y + z * z) * light.radiance[c];
    }
    return sum;
  }
  // Signs of 40 x 40 small quads along a road, in two colours, and one large quad.
  std::shared_ptr<Surface> signs(unsigned count) {
    auto surface = std::make_shared<Surface>();
    auto &s = *surface;
    const auto quad = [&](float x, float y, float z, float size, float u) {
      const uint32_t base = uint32_t(s.vertices.size());
      s.vertices.push_back({{x, y, z}, {u, .5f}, {1, 1, 1, 1}});
      s.vertices.push_back({{x + size, y, z}, {u, .5f}, {1, 1, 1, 1}});
      s.vertices.push_back({{x + size, y + size, z}, {u, .5f}, {1, 1, 1, 1}});
      s.vertices.push_back({{x, y + size, z}, {u, .5f}, {1, 1, 1, 1}});
      s.indices.insert(s.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    for (unsigned sign = 0; sign < count; ++sign)
      for (unsigned y = 0; y < 40; ++y)
        for (unsigned x = 0; x < 40; ++x)
          quad(x * .05f, 4 + y * .05f, sign * 25.f, .05f, x < 20 ? .25f : .75f);
    quad(-10, 0, -10, 6, .25f);
    return surface;
  }
  Draw glowing(std::shared_ptr<Surface> surface, uint64_t id) {
    Draw draw;
    draw.surface = std::move(surface);
    draw.material = std::make_shared<Material>();
    std::fill_n(draw.material->emission, 3, 5.f);
    draw.material->emissionTexture = std::make_shared<Texture>();
    draw.material->emissionTexture->pixels = {2, 1, false, {{255, 40, 0, 255, 0, 60, 255, 255}}};
    draw.model = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 100, 0, 0, 1};
    draw.instanceId = id;
    return draw;
  }
  // 1 if the edges of a one-sided light turn so that it shines towards the front
  // of its surface, -1 if they turn the other way: what is compared here is how
  // joined lights spread, on the front, whichever way that is settled.
  double frontTurn = 1;
  // Error of joined lights: what a wall at `distance` along `facing` receives
  // (unshadowed) from the joined lights, against a light a triangle.
  double received(const std::vector<SphereLight> &lights, const std::array<double, 3> &at,
                  const std::array<double, 3> &facing) {
    double sum = 0;
    for (const auto &light : lights) {
      double e[2][3], n[3];
      for (unsigned c = 0; c < 3; ++c) {
        e[0][c] = light.corners[1][c] - light.corners[0][c];
        e[1][c] = light.corners[2][c] - light.corners[0][c];
      }
      for (unsigned c = 0; c < 3; ++c)
        n[c] = .5 * frontTurn * (e[0][(c + 1) % 3] * e[1][(c + 2) % 3] - e[0][(c + 2) % 3] * e[1][(c + 1) % 3]);
      // Midpoints of a triangle split `steps` ways; small ones need fewer.
      const unsigned steps = light.radius > .1f ? 24 : 2;
      for (unsigned i = 0; i < steps; ++i)
        for (unsigned j = 0; j < 2 * (steps - i) - 1; ++j) {
          const double a = (i + (j % 2 ? 2. : 1.) / 3) / steps, b = (j / 2 + (j % 2 ? 2. : 1.) / 3) / steps;
          double d[3], distance2 = 0, receives = 0, emits = 0;
          for (unsigned c = 0; c < 3; ++c) {
            d[c] = light.corners[0][c] + a * e[0][c] + b * e[1][c] - at[c];
            distance2 += d[c] * d[c];
            receives += d[c] * facing[c];
            emits -= d[c] * n[c];
          }
          sum += light.radiance[1] * std::max(receives, 0.) * std::max(emits, 0.) /
                 (steps * steps * distance2 * distance2);
        }
    }
    return sum;
  }
  // A patch of glowing quads: from, its two edges, how many quads each way.
  void patch(Surface &s, const std::array<float, 3> &from, const std::array<float, 3> &u, const std::array<float, 3> &v,
             unsigned across, unsigned down) {
    for (unsigned y = 0; y < down; ++y)
      for (unsigned x = 0; x < across; ++x) {
        const auto base = uint32_t(s.vertices.size());
        for (const auto &[i, j] : {std::pair{0u, 0u}, {1u, 0u}, {1u, 1u}, {0u, 1u}}) {
          Vertex vertex{};
          for (unsigned c = 0; c < 3; ++c)
            vertex.position[c] = from[c] + u[c] * float(x + i) / float(across) + v[c] * float(y + j) / float(down);
          s.vertices.push_back(vertex);
        }
        s.indices.insert(s.indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
      }
  }
  double milliseconds(std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
  }
  std::vector<SphereLight> scatter(std::mt19937 &random, uint64_t group, unsigned count) {
    std::vector<SphereLight> lights(count);
    const float at[3] = {float(random() % 20000) / 10, float(random() % 200) / 10, float(random() % 20000) / 10};
    for (unsigned i = 0; i < count; ++i) {
      auto &light = lights[i];
      light.id = group * 100000 + i;
      light.group = group;
      light.rank = i;
      light.triangle = 1;
      light.radius = .5f;
      for (unsigned c = 0; c < 3; ++c) {
        light.position[c] = at[c] + float(random() % 100) / 50;
        light.radiance[c] = 1 + float(random() % 8);
        for (unsigned v = 0; v < 3; ++v)
          light.corners[v][c] = light.position[c] + (v == c ? .5f : 0);
      }
    }
    return lights;
  }
} // namespace

int main() {
  const std::array<float, 4> uv{1, 1, 0, 0};
  {
    // The front of a patch of x and y is +z.
    auto flat = std::make_shared<Surface>();
    patch(*flat, {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, 1, 1);
    SurfaceEmissionCache cache;
    auto draw = glowing(flat, 1);
    draw.material->emissionTexture = nullptr;
    const auto lights = cache.emitters(draw, cache.reduce(draw, uv));
    require(lights && !lights->empty(), "A glowing patch has no lights");
    const auto &c = lights->front().corners;
    frontTurn = (c[1][0] - c[0][0]) * (c[2][1] - c[0][1]) > (c[1][1] - c[0][1]) * (c[2][0] - c[0][0]) ? 1 : -1;
  }
  // Joined lights against one a triangle, on walls near a flat sign, a neon
  // tube, a sign around a corner, a ring and a curved sheet (cells of 1 m),
  // with one and with two lamps a patch.
  for (const unsigned perPatch : {1u, 2u}) {
    std::printf("Up to %u a patch\n", perPatch);
    const auto measure = [&](const char *name, std::shared_ptr<Surface> surface, const std::array<double, 3> &origin,
                             const std::array<double, 3> &u, const std::array<double, 3> &v,
                             const std::array<double, 3> &away, double most) {
      auto draw = glowing(std::move(surface), 9);
      draw.material->emissionTexture = nullptr;
      draw.model = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
      SurfaceEmissionCache each, joined;
      const auto all = each.emitters(draw, each.reduce(draw, uv));
      joined.mergeDistance = 1;
      joined.lampsPerPatch = perPatch;
      joined.reduce(draw, uv);
      joined.wait();
      const auto few = joined.emitters(draw, joined.reduce(draw, uv));
      const auto before = power(*all), after = power(*few);
      require(std::abs(after[1] / before[1] - 1) < 1e-4, "Joining triangles changed the sum of their light");
      for (unsigned c = 0; c < 3; ++c) {
        const auto middle = [&](const std::vector<SphereLight> &lights) {
          double sum = 0;
          for (const auto &light : lights)
            sum += power({light})[1] * (light.corners[0][c] + light.corners[1][c] + light.corners[2][c]) / 3;
          return sum / power(lights)[1];
        };
        require(std::abs(middle(*all) - middle(*few)) < .15, "Joining triangles moved their centre of light");
      }
      std::set<uint64_t> ids;
      for (const auto &light : *few)
        ids.insert(light.id);
      require(ids.size() == few->size(), "Two lamps share a name");
      std::printf("%-26s %5zu triangles, %3zu lamps, error:", name, all->size(), few->size());
      for (const double distance : {.1, .25, .5, 1., 2., 4.}) {
        std::vector<std::pair<double, double>> values;
        double peak = 0;
        for (double x = -.95; x < 5; x += .3)
          for (double y = -.95; y < 3; y += .3) {
            std::array<double, 3> at, facing;
            for (unsigned c = 0; c < 3; ++c) {
              at[c] = origin[c] + x * u[c] + y * v[c] + distance * away[c];
              facing[c] = -away[c];
            }
            values.emplace_back(received(*all, at, facing), received(*few, at, facing));
            peak = std::max(peak, values.back().first);
          }
        double error = 0;
        size_t counted = 0;
        for (const auto &[exact, joint] : values)
          if (exact > .1 * peak) {
            error += (joint / exact - 1) * (joint / exact - 1);
            ++counted;
          }
        error = std::sqrt(error / double(counted));
        std::printf(" %.0f %% at %g m", 100 * error, distance);
        if (distance == 1)
          require(error < most, "Joined lights are not where the surface glows");
      }
      std::printf("\n");
      return few;
    };
    auto sign = std::make_shared<Surface>();
    patch(*sign, {0, 0, 0}, {4, 0, 0}, {0, 2, 0}, 40, 20);
    measure("Flat sign 4 x 2 m:", sign, {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, .12);
    // A tube of 8 sides, 4 cm thick, 4 m long.
    auto tube = std::make_shared<Surface>();
    for (unsigned side = 0; side < 8; ++side) {
      const float a = 6.2831853f * float(side) / 8, b = 6.2831853f * float(side + 1) / 8;
      patch(*tube, {0, .02f * std::sin(a), .02f * std::cos(a)}, {4, 0, 0},
            {0, .02f * (std::sin(b) - std::sin(a)), .02f * (std::cos(b) - std::cos(a))}, 40, 1);
    }
    for (size_t i = 0; i < tube->indices.size(); i += 3)
      std::swap(tube->indices[i + 1], tube->indices[i + 2]); // outwards
    measure("Tube 4 m, 4 cm thick:", tube, {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, .12);
    // Two faces of 2 x 2 m that meet at a right angle, square to the axes and
    // turned by 45 degrees (both faces then lean to one axis), seen by a wall
    // across the corner.
    for (const bool turned : {false, true}) {
      auto corner = std::make_shared<Surface>();
      const float h = std::sqrt(.5f);
      const std::array<float, 3> p = turned ? std::array<float, 3>{2 * h, 0, 2 * h} : std::array<float, 3>{0, 0, 2};
      const std::array<float, 3> q = turned ? std::array<float, 3>{2 * h, 0, -2 * h} : std::array<float, 3>{2, 0, 0};
      patch(*corner, {0, 0, 0}, p, {0, 2, 0}, 20, 20);
      patch(*corner, p, q, {0, 2, 0}, 20, 20);
      // It bulges between its two faces: away from the chord, at its edge.
      std::array<double, 3> along, away;
      for (unsigned c = 0; c < 3; ++c) {
        along[c] = (p[c] + q[c]) / (2 * std::sqrt(2.));
        away[c] = (p[c] - q[c]) / (2 * std::sqrt(2.));
      }
      const std::array<double, 3> origin{p[0] - 2 * along[0], 0, p[2] - 2 * along[2]};
      const auto lamps =
          measure(turned ? "Corner 2 + 2 m, turned:" : "Corner 2 + 2 m:", corner, origin, along, {0, 1, 0}, away, .15);
      for (const auto &light : *lamps)
        for (const auto &c : light.corners) {
          const double s = (c[0] * p[0] + c[2] * p[2]) / 4, t = ((c[0] - p[0]) * q[0] + (c[2] - p[2]) * q[2]) / 4;
          const double fromFirst = std::abs(c[0] * q[0] + c[2] * q[2]) / 2,
                       fromSecond = std::abs((c[0] - p[0]) * p[0] + (c[2] - p[2]) * p[2]) / 2;
          require((fromFirst < 1e-3 && s > -1e-3 && s < 1.001) || (fromSecond < 1e-3 && t > -1e-3 && t < 1.001),
                  "A corner sign's lamp reaches out of its faces");
          require(c[1] > -1e-3 && c[1] < 2.001, "A lamp reaches past its sign");
        }
    }
    // A flat ring, 1.6 m across with a band of 15 cm, and a quarter of a
    // cylinder 1 m in radius, 2 m high, that bulges towards the wall.
    auto ring = std::make_shared<Surface>(), sheet = std::make_shared<Surface>();
    for (unsigned k = 0; k < 64; ++k) {
      const auto at = [&](unsigned i, float radius) {
        const float a = 6.2831853f * float(i) / 64;
        return std::array<float, 3>{1 + radius * std::cos(a), 1 + radius * std::sin(a), 0};
      };
      const auto base = uint32_t(ring->vertices.size());
      for (const auto &p : {at(k, .65f), at(k, .8f), at(k + 1, .8f), at(k + 1, .65f)})
        ring->vertices.push_back({{p[0], p[1], p[2]}, {}, {1, 1, 1, 1}});
      ring->indices.insert(ring->indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
    }
    for (unsigned k = 0; k < 20; ++k) {
      const float a = 1.5707963f * (float(k) / 20 - .5f), b = 1.5707963f * (float(k + 1) / 20 - .5f);
      patch(*sheet, {1 + std::sin(a), 0, std::cos(a)}, {std::sin(b) - std::sin(a), 0, std::cos(b) - std::cos(a)},
            {0, 2, 0}, 1, 20);
    }
    measure("Ring 1.6 m, band 15 cm:", ring, {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, .15);
    measure("Curved sheet 1.4 x 2 m:", sheet, {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, .15);
    // Both sides of a wall 10 cm thick, two shelves behind each other and a
    // car's two tail lights, each within one cell: a lamp each, where it glows.
    const auto apart = [&](const char *what, const std::vector<std::array<std::array<float, 3>, 3>> &patches) {
      auto surface = std::make_shared<Surface>();
      for (const auto &[from, u, v] : patches)
        patch(*surface, from, u, v, 4, 4);
      const auto lamps = measure(what, surface, {0, 0, .5}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, 1e9);
      size_t expected = 0; // tiny ones have one whatever the setting
      for (const auto &[from, u, v] : patches)
        expected += std::max(std::hypot(u[0], u[1], u[2]), std::hypot(v[0], v[1], v[2])) > .25f ? perPatch : 1;
      require(lamps->size() == expected, "Glowing parts that are apart share a lamp");
      for (const auto &light : *lamps) {
        bool inside = false;
        for (const auto &[from, u, v] : patches) {
          bool all = true;
          for (const auto &c : light.corners)
            for (unsigned k = 0; k < 3; ++k) {
              const float ends[2] = {std::min({from[k], from[k] + u[k], from[k] + v[k]}),
                                     std::max({from[k], from[k] + u[k], from[k] + v[k]})};
              all &= c[k] > ends[0] - 1e-3f && c[k] < ends[1] + 1e-3f;
            }
          inside |= all;
        }
        require(inside, "A lamp reaches past what glows");
      }
    };
    apart("Both sides of a wall:",
          {{{{.1f, .1f, .4f}, {.6f, 0, 0}, {0, .4f, 0}}}, {{{.1f, .1f, .5f}, {0, .4f, 0}, {.6f, 0, 0}}}});
    apart("Two planes, one way:",
          {{{{.1f, .1f, .4f}, {.6f, 0, 0}, {0, .4f, 0}}}, {{{.1f, .1f, .5f}, {.6f, 0, 0}, {0, .4f, 0}}}});
    apart("Two tail lights:",
          {{{{.05f, .1f, .4f}, {.2f, 0, 0}, {0, .1f, 0}}}, {{{.75f, .1f, .4f}, {.2f, 0, 0}, {0, .1f, 0}}}});
  }
  {
    const auto draw = glowing(signs(12), 1);
    SurfaceEmissionCache each, joined;
    const auto all = each.emitters(draw, each.reduce(draw, uv));
    require(all->size() == 12 * 3200 + 2, "Every triangle is a light by default");
    joined.mergeDistance = 1; // .5 of the surface's own units
    joined.lampsPerPatch = 1;
    const uint64_t pending = joined.pending;
    {
      // At first by a few of its triangles, with about its light.
      const auto first = joined.reduce(draw, uv);
      require(!first->empty() && first->size() <= 128 && joined.pending != pending,
              "A large surface was estimated in place");
      const auto whole = power(*all), quick = power(*joined.emitters(draw, first));
      require(std::abs((quick[0] + quick[1] + quick[2]) / (whole[0] + whole[1] + whole[2]) - 1) < .3,
              "A new surface does not shine about as it will");
    }
    joined.wait();
    require(joined.finished() == 1, "The background's surfaces are not counted");
    const auto reduction = joined.reduce(draw, uv);
    require(reduction == joined.reduce(draw, uv), "A finished estimate was made again");
    const auto few = joined.emitters(draw, reduction);
    // 2 x 2 units a sign, in cells of half a unit, split where the grid falls.
    require(few->size() >= 12 * 16 && few->size() <= 12 * 40, "Triangles were not joined by their distance");
    const auto before = power(*all), after = power(*few);
    for (unsigned c = 0; c < 3; ++c)
      require(std::abs(after[c] / before[c] - 1) < 1e-4, "Joining triangles changed the sum of their light");
    unsigned large = 0;
    for (const auto &light : *few)
      large += light.radius > 5;
    require(large == 2, "Triangles as large as the distance are their own lights");
    // Each sign's light stays at the sign.
    std::map<int, double> bySign, bySignJoined;
    for (const auto &light : *all)
      if (light.radius < 5)
        bySign[int(std::lround(light.position[2] / 50))] += power({light})[0];
    for (const auto &light : *few)
      if (light.radius < 5)
        bySignJoined[int(std::lround(light.position[2] / 50))] += power({light})[0];
    require(bySign.size() == 12 && bySignJoined.size() == 12, "A sign lost its light");
    for (const auto &[sign, light] : bySign)
      require(std::abs(bySignJoined[sign] / light - 1) < 1e-3, "Light moved between signs");
    // Another colour: the last estimate is shown until the new one is there.
    auto red = draw;
    red.material = std::make_shared<Material>(*draw.material);
    red.material->emission[1] = 0;
    require(joined.reduce(red, uv) == reduction, "A changed glow went out while it was estimated");
    joined.wait();
    require(power(*joined.emitters(red, joined.reduce(red, uv)))[1] == 0, "A changed glow kept its old light");
    // Two a patch, switched while it runs: the ones there stay until then.
    joined.lampsPerPatch = 2;
    require(!joined.reduce(draw, uv)->empty(), "The lamps went out while their number changed");
    joined.wait();
    const auto two = joined.emitters(draw, joined.reduce(draw, uv));
    require(two->size() > few->size() && two->size() <= 2 * few->size(), "Two lamps a patch are not made");
    const auto doubled = power(*two);
    for (unsigned c = 0; c < 3; ++c)
      require(std::abs(doubled[c] / before[c] - 1) < 1e-4, "Two lamps a patch changed the sum of their light");
    std::printf("12 signs, %zu glowing triangles: %zu lamps with one a patch, %zu with two\n", all->size(), few->size(),
                two->size());
    joined.lampsPerPatch = 1;
    require(joined.reduce(draw, uv) == reduction, "One lamp a patch was estimated again");
    // The material may go, or lose its texels to the graphics card.
    auto other = glowing(signs(40), 2);
    joined.reduce(other, uv);
    other.material->emissionTexture->pixels.mips.clear();
    joined.wait();
    require(!joined.reduce(other, uv)->empty(), "Texels released during an estimate");
    const auto start = std::chrono::steady_clock::now();
    SurfaceEmissionCache timed;
    timed.reduce(glowing(signs(120), 3), uv);
    const double inPlace = milliseconds(start);
    timed.mergeDistance = 1;
    const auto queue = std::chrono::steady_clock::now();
    timed.reduce(glowing(signs(120), 4), uv);
    std::printf(
        "384,000 glowing triangles: %.1f ms in place, (with the making of the mesh) %.1f ms in the background\n",
        inPlace, milliseconds(queue));
  }
  {
    std::mt19937 random(99);
    LightBvh shown, reference;
    LightTreeBuilds builds;
    std::vector<SphereLight> lights;
    for (uint64_t group = 1; group <= 1000; ++group) {
      const auto added = scatter(random, group, 30);
      lights.insert(lights.end(), added.begin(), added.end());
    }
    double slowest = 0, whole = 0;
    uint64_t serial = 0, generation = 0, group = 1000, lighting = 0;
    bool wholeCopy = false;
    unsigned layouts = 0;
    for (unsigned frame = 0; frame < 3000; ++frame) {
      LightBvh::InputChanges changes;
      changes.serial = ++serial;
      changes.previous = serial - 1;
      // A few surfaces move, others come into view; twice the layout changes.
      if (frame) {
        for (unsigned k = 0; k < 4; ++k) {
          const uint32_t first = 30 * (random() % 20);
          for (uint32_t i = first; i < first + 30; ++i) {
            lights[i].position[0] += .1f;
            for (auto &corner : lights[i].corners)
              corner[0] += .1f;
          }
          changes.ranges.emplace_back(first, first + 30);
        }
        std::sort(changes.ranges.begin(), changes.ranges.end());
        changes.ranges.erase(std::unique(changes.ranges.begin(), changes.ranges.end()), changes.ranges.end());
        if (frame % 5 == 0 && frame < 2400) {
          const auto added = scatter(random, ++group, 10 + random() % 20);
          lights.insert(lights.end(), added.begin(), added.end());
          changes.appended = uint32_t(added.size());
        }
        if (frame == 700 || frame == 1500) {
          std::rotate(lights.begin(), lights.begin() + 3000, lights.end());
          changes = {serial, 0, {}, 0};
          ++layouts;
        }
      }
      const uint64_t taken = builds.taken, started = builds.started;
      const auto start = std::chrono::steady_clock::now();
      builds.update(shown, lights, changes);
      const double spent = milliseconds(start);
      if (frame && changes.previous)
        slowest = std::max(slowest, spent);
      if (std::getenv("REMIX_TEST_TIMES"))
        std::printf("time %s%s%s%s %.3f\n", changes.previous ? "" : "layout ", builds.taken != taken ? "taken " : "",
                    builds.started != started ? "started " : "", changes.appended ? "appended" : "", spent);
      require(shown.generation > generation, "A changed tree kept its generation");
      LightBvh::Ranges emitters, nodes;
      if (builds.taken != taken) {
        require(!shown.changedSince(shown.instance(), generation, emitters, nodes),
                "A tree built in the background was uploaded in parts");
        const auto *remap = shown.leafRemap(shown.builds - 1);
        require(remap && std::all_of(remap->begin(), remap->end(),
                                     [&](uint32_t leaf) {
                                       return leaf <= shown.nodes().size() &&
                                              (!leaf || shown.nodes()[leaf - 1].links[3] == 1);
                                     }),
                "The leaves of the last tree lead nowhere");
        wholeCopy = true;
      }
      generation = shown.generation;
      require(shown.lightingGeneration >= lighting, "The lighting's generation went back");
      lighting = shown.lightingGeneration;
      if (frame % 100 == 99 || builds.taken != taken) {
        // The same lights, each as it is now, and their whole power at the root.
        std::map<uint64_t, const SphereLight *> held;
        for (const auto &light : shown.lights())
          if (light.radiance[0] > 0)
            held[light.id] = &light;
        require(held.size() == lights.size(), "The tree lost or kept lights");
        for (const auto &light : lights) {
          const auto found = held.find(light.id);
          require(found != held.end() && *found->second == light, "A light in the tree is not the scene's");
        }
        const auto start = std::chrono::steady_clock::now();
        LightBvh fresh;
        fresh.update(lights);
        whole = std::max(whole, milliseconds(start));
        const auto &a = shown.nodes()[0], &b = fresh.nodes()[0];
        require(std::abs(a.minimumPower[3] / b.minimumPower[3] - 1) < 1e-3, "The tree's power is not the lights'");
        for (unsigned c = 0; c < 3; ++c)
          require(a.minimumPower[c] <= b.minimumPower[c] + 1e-2f && a.maximum[c] >= b.maximum[c] - 1e-2f,
                  "The tree's bounds miss lights");
      }
      if (frame % 300 == 0)
        builds.wait();
    }
    require(wholeCopy && builds.started >= 5 && builds.taken >= 3, "Due builds were not made in the background");
    require(shown.builds <= builds.taken + 2, "Builds were made in place");
    std::printf("%zu lights: %llu builds in the background (%llu taken, %llu dropped), slowest update %.2f ms, "
                "a whole build %.2f ms\n",
                lights.size(), (unsigned long long)builds.started, (unsigned long long)builds.taken,
                (unsigned long long)builds.dropped, slowest, whole);
  }
  std::puts("Joined emitters and background light tree builds passed");
}
