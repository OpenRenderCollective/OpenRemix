#include "scene/emission.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <thread>

namespace remix::scene {
  namespace {
    constexpr size_t skinnedEmitterBudget = 1024;
    constexpr size_t rimEmitters = 256; // a portal rim's lights (triangleEmitters)
    // Texture channels have only 256 possible inputs. Animated texture snapshots
    // invalidate the reduction cache, but not this conversion or the quadrature.
    const auto linearChannels = [] {
      std::array<std::array<float, 256>, 2> values{};
      for (unsigned i = 0; i < 256; ++i) {
        const float value = i / 255.f;
        values[0][i] = value;
        values[1][i] = std::pow(value, 2.2f); // sRGB-encoded: gamma 2.2
      }
      return values;
    }();
    const auto emissionSamples = [] {
      std::array<std::array<float, 3>, 256> weights{};
      for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
          const float a = std::sqrt((x + .5f) / 16), b = (y + .5f) / 16;
          weights[y * 16 + x] = {1 - a, a * (1 - b), a * b};
        }
      return weights;
    }();
    // The dynamic textures (remixapi_TextureInfoDynamicEXT) a material's
    // emission reads, locked: their texels change under these locks.
    struct DynamicTextures {
      std::unique_lock<std::mutex> locks[2];
      uint64_t revision = 0; // sum of the textures' revisions
      bool any = false;
      explicit DynamicTextures(const Material &m) {
        TextureUpdates *updates[2] = {
            m.emissionTexture && m.emissionTexture->dynamic ? m.emissionTexture->updates.get() : nullptr,
            m.selfIllumination && m.texture && m.texture->dynamic ? m.texture->updates.get() : nullptr};
        if (updates[0] == updates[1])
          updates[1] = nullptr;
        if (updates[1] && (!updates[0] || std::less<>()(updates[1], updates[0])))
          std::swap(updates[0], updates[1]); // one lock order
        for (unsigned i = 0; i < 2; ++i)
          if (updates[i]) {
            locks[i] = std::unique_lock(updates[i]->lock);
            revision += updates[i]->revision;
            any = true;
          }
      }
    };
    // A triangle's emission; `cached`: through Material::emissionCache. The
    // caller holds the locks of the material's dynamic textures.
    // `textureCoverage`: each sample weighed by the albedo texture's alpha.
    std::array<float, 3> emission(const Draw &draw, uint32_t triangle, const float *transform, bool textureCoverage,
                                  bool cached = true);
  } // namespace

  // A blended draw shows its emission times its coverage (the texture stage's
  // alpha, as opacity.cpp's combinedAlpha reads it): an additive glow drawn
  // as a coverage sheet covers little where it is faint, and fades by its
  // instance's factor. Its light must be what it shows, not its emission at
  // full coverage. The texture's alpha goes into each triangle's estimate (it
  // is cached with it), the vertices' alpha into the surface's reduction, and
  // the factor and tint into the draw's emitters, so a fading draw is not
  // sampled again. A draw that does not blend covers fully.
  EmissionCoverage emissionCoverage(const Draw &draw) {
    EmissionCoverage c;
    const auto &b = draw.blend;
    if (!b.enabled)
      return c;
    const auto uses = [&](uint32_t source) {
      return (b.alphaOpTexture != 2 && b.alpha1 == source) || (b.alphaOpTexture != 1 && b.alpha2 == source);
    };
    c.texture = uses(1);
    c.vertex = uses(2);
    if (uses(3))
      c.scale *= (b.factor >> 24) / 255.f;
    if (b.alphaOpTexture == 4 || b.alphaOpTexture == 5)
      c.scale *= b.alphaOpTexture == 5 ? 4.f : 2.f;
    c.scale *= std::clamp(draw.material->tint[3], 0.f, 1.f);
    return c;
  }
  // A skinned surface's emitters are made again every frame it moves, and
  // the light tree's dynamic part with them: a dense emissive replacement
  // mesh (100k triangles) made tens of thousands of lights a frame. Beyond
  // skinnedEmitterBudget its triangles are kept each with a probability in
  // proportion to its power (radiance times its area at rest), chosen by a
  // hash of the triangle (the same ones every frame), and a kept one carries
  // its expected share of the power left out: the surface lights its
  // surroundings as before, from fewer, brighter triangles. It still shows
  // its whole emission where seen (the material, not these lights).
  static void thinEmitters(const Surface &s, SurfaceEmissionCache::Reduction &reduction) {
    const size_t count = reduction.size();
    std::vector<double> power(count);
    for (size_t i = 0; i < count; ++i) {
      const auto &t = reduction[i];
      const float *p[3];
      for (unsigned v = 0; v < 3; ++v)
        p[v] = s.vertices[s.indices[t.index * 3 + v]].position;
      const double a[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]},
                   b[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
      const double cross[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
      const double area = .5 * std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
      power[i] = area * (.2126 * t.radiance[0] + .7152 * t.radiance[1] + .0722 * t.radiance[2]);
    }
    // Probabilities min(1, k power), k such that they sum to the budget: the
    // triangles that reach 1 are kept whole and the rest share what is left.
    std::vector<double> sorted(power);
    std::sort(sorted.begin(), sorted.end(), std::greater<>());
    double rest = 0;
    for (const double value : sorted)
      rest += value;
    if (!(rest > 0))
      return;
    double scale = 0;
    for (size_t whole = 0; whole < count; ++whole) {
      scale = double(skinnedEmitterBudget - whole) / rest;
      if (whole + 1 >= skinnedEmitterBudget || sorted[whole] * scale <= 1)
        break;
      rest -= sorted[whole];
    }
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
      const double chance = std::min(1., power[i] * scale);
      auto t = reduction[i];
      // splitmix64 of the triangle's index: in [0, 1).
      uint64_t z = t.index + 0x9e3779b97f4a7c15ull;
      z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
      z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
      z ^= z >> 31;
      if (!(chance > 0) || double(z >> 11) * 0x1p-53 >= chance)
        continue;
      for (auto &channel : t.radiance)
        channel = float(channel / chance);
      reduction[kept++] = t;
    }
    reduction.resize(kept);
  }

  // Merging (below) works on these: a luminous triangle's power (radiance
  // times area, by channel), its corners and where it faces.
  namespace {
    using Double3 = std::array<double, 3>;
    double dot(const Double3 &a, const Double3 &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
    Double3 cross(const Double3 &a, const Double3 &b) {
      return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    }
    Double3 unit(const Double3 &a) {
      const double length = std::sqrt(dot(a, a));
      return length > 0 ? Double3{a[0] / length, a[1] / length, a[2] / length} : Double3{0, 0, 1};
    }
    struct Glowing {
      std::array<int32_t, 4> key; // its cell and the axis it faces
      Double3 power, center, normal;
      std::array<Double3, 3> corners;
      double area, luminous;
      uint32_t index; // in the reduction
    };
    // The plane a group of them lies in, and how its light spreads there.
    struct Spread {
      Double3 center{}, normal{}, along{}, across{};
      double major = 0, minor = 0; // variances
    };
    Spread spreadOf(std::span<const Glowing> parts) {
      Spread s;
      double sum = 0;
      for (const auto &part : parts) {
        sum += part.luminous;
        for (unsigned c = 0; c < 3; ++c) {
          s.center[c] += part.luminous * part.center[c];
          s.normal[c] += part.area * part.normal[c];
        }
      }
      for (auto &c : s.center)
        c /= sum;
      s.normal = unit(s.normal);
      const auto &n = s.normal;
      const Double3 u = unit(cross(std::abs(n[0]) < .7 ? Double3{1, 0, 0} : Double3{0, 1, 0}, n)), v = cross(n, u);
      double uu = 0, uv = 0, vv = 0;
      for (const auto &part : parts) {
        const auto add = [&](const Double3 &p, const Double3 &from, double weight) {
          const Double3 d{p[0] - from[0], p[1] - from[1], p[2] - from[2]};
          const double x = dot(d, u), y = dot(d, v);
          uu += weight * x * x, uv += weight * x * y, vv += weight * y * y;
        };
        add(part.center, s.center, part.luminous / sum);
        for (const auto &corner : part.corners)
          add(corner, part.center, part.luminous / sum / 12);
      }
      const double mean = (uu + vv) / 2, apart = std::hypot((uu - vv) / 2, uv);
      s.major = mean + apart, s.minor = std::max(mean - apart, 0.);
      const double angle = .5 * std::atan2(2 * uv, uu - vv), c = std::cos(angle), d = std::sin(angle);
      for (unsigned k = 0; k < 3; ++k)
        s.along[k] = c * u[k] + d * v[k];
      s.across = cross(n, s.along);
      return s;
    }
    // Splits a group until one flat lamp can stand for each part: what faces
    // more than 40 degrees away from the rest (a corner), lies in another plane
    // (the other side of a wall, a shelf behind) or apart from it (a car's two
    // tail lights) is a part of its own. A lamp between them would stand in a
    // wall or where nothing glows. Appends each part's end to `ends`.
    void split(std::span<Glowing> all, size_t first, size_t end, double cell, unsigned level,
               std::vector<size_t> &ends) {
      const auto parts = all.subspan(first, end - first);
      size_t cut = 0;
      if (parts.size() > 1 && level < 24) {
        const auto s = spreadOf(parts);
        const auto farthest = [&](const Double3 &from) {
          return *std::min_element(parts.begin(), parts.end(), [&](const Glowing &a, const Glowing &b) {
            return dot(a.normal, from) < dot(b.normal, from);
          });
        };
        if (const auto a = farthest(s.normal).normal; dot(a, s.normal) < .766) {
          const auto b = farthest(a).normal;
          cut = size_t(std::stable_partition(parts.begin(), parts.end(),
                                             [&](const Glowing &p) { return dot(p.normal, a) >= dot(p.normal, b); }) -
                       parts.begin());
        }
        const auto apart = [&](const Double3 &axis, double gap, double range) {
          const auto low = [&](const Glowing &p) {
            return std::min({dot(p.corners[0], axis), dot(p.corners[1], axis), dot(p.corners[2], axis)});
          };
          const auto high = [&](const Glowing &p) {
            return std::max({dot(p.corners[0], axis), dot(p.corners[1], axis), dot(p.corners[2], axis)});
          };
          std::vector<std::pair<double, double>> spans;
          spans.reserve(parts.size());
          for (const auto &p : parts)
            spans.emplace_back(low(p), high(p));
          std::sort(spans.begin(), spans.end());
          double reached = spans[0].second, widest = gap, at = 0;
          for (const auto &[from, to] : spans) {
            if (from - reached > widest)
              widest = from - reached, at = (from + reached) / 2, cut = 1;
            reached = std::max(reached, to);
          }
          if (!cut && reached - spans[0].first > range)
            at = (reached + spans[0].first) / 2, cut = 1;
          if (cut)
            cut = size_t(std::stable_partition(parts.begin(), parts.end(),
                                               [&](const Glowing &p) { return dot(p.center, axis) < at; }) -
                         parts.begin());
          if (cut == parts.size())
            cut = 0;
        };
        constexpr double any = std::numeric_limits<double>::max();
        if (!cut)
          apart(s.normal, cell / 16, cell / 4);
        if (!cut)
          apart(s.along, cell / 4, any);
        if (!cut)
          apart(s.across, cell / 4, any);
      }
      if (!cut) {
        ends.push_back(end);
        return;
      }
      split(all, first, first + cut, cell, level + 1, ends);
      split(all, first + cut, end, cell, level + 1, ends);
    }
    using Corners = std::array<std::array<float, 3>, 3>;
    struct Shape {
      Corners one{}, two[2]{};
      double area = 0, pairArea = 0; // 0: there is none
    };
    // The lamp of one part, in its plane at its centre of light, with the
    // light's extent along and across it (a tube's is as long and thin as the
    // tube): one triangle, and with `perPatch` 2 also two that make a
    // parallelogram, where that covers the part clearly better (a rectangle, a
    // strip; not a triangle) and the part is not tiny. It touches the frontmost
    // point, so what it stands for does not shade it, and is made smaller where
    // it would reach past what glows: into the frame or wall beside a sign, or
    // through it.
    Shape shape(std::span<const Glowing> parts, double cell, unsigned perPatch) {
      Shape result;
      const auto s = spreadOf(parts);
      if (!(s.major > 0))
        return result;
      const double along = std::sqrt(8 * s.major), across = std::max(std::sqrt(8 * s.minor), 1e-3 * along);
      // The outline (convex) of what glows, about the centre, in units of the
      // extent, counterclockwise.
      using Point = std::array<double, 2>;
      std::vector<Point> points, outline;
      points.reserve(parts.size() * 3);
      double front = 0;
      for (const auto &part : parts)
        for (const auto &corner : part.corners) {
          const Double3 d{corner[0] - s.center[0], corner[1] - s.center[1], corner[2] - s.center[2]};
          points.push_back({dot(d, s.along) / along, dot(d, s.across) / across});
          front = std::max(front, dot(d, s.normal));
        }
      std::sort(points.begin(), points.end());
      const auto outside = [](const Point &a, const Point &b, const Point &p) {
        return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]);
      };
      for (unsigned half = 0; half < 2; ++half) {
        const size_t base = outline.size();
        for (const auto &p : points) {
          while (outline.size() >= base + 2 && outside(outline[outline.size() - 2], outline.back(), p) <= 0)
            outline.pop_back();
          outline.push_back(p);
        }
        outline.pop_back();
        std::reverse(points.begin(), points.end());
      }
      // A regular triangle or square in these units, at the turn that lets it
      // be largest. At scale 1 it spreads its light as wide as the part does.
      struct Fit {
        unsigned count;
        double radius, scale = 0, angle = 0;
        Point corner(unsigned v) const {
          const double turned = angle + 6.283185307179586 * v / count;
          return {radius * std::cos(turned), radius * std::sin(turned)};
        }
      };
      const auto attempt = [&](Fit &best, double angle) {
        Fit fit{best.count, best.radius, 1, angle};
        for (unsigned v = 0; v < fit.count; ++v) {
          const auto corner = fit.corner(v);
          for (size_t i = 0; i < outline.size(); ++i) {
            const auto &p = outline[i], &q = outline[(i + 1) % outline.size()];
            const double nx = q[1] - p[1], ny = p[0] - q[0], reach = nx * corner[0] + ny * corner[1];
            if (reach > 0)
              fit.scale = std::min(fit.scale, std::max(nx * p[0] + ny * p[1], 0.) / reach);
          }
        }
        if (fit.scale > best.scale)
          best = fit;
      };
      const auto largest = [&](unsigned count, double radius) {
        Fit best{count, radius};
        const double step = 6.283185307179586 / (24 * count);
        for (unsigned turn = 0; turn < 24; ++turn)
          attempt(best, turn * step);
        // (A square patch's axes lie anywhere: between two steps, too.)
        if (const double around = best.angle; count == 4 && best.scale < 1)
          for (int turn = -7; turn <= 7; ++turn)
            attempt(best, around + turn * step / 8);
        return best;
      };
      const auto place = [&](const Fit &fit, unsigned triangle, Corners &corners) {
        for (unsigned v = 0; v < 3; ++v) {
          const auto p = fit.corner(v ? v + triangle : 0);
          for (unsigned c = 0; c < 3; ++c)
            corners[v][c] = float(s.center[c] + front * s.normal[c] +
                                  fit.scale * (p[0] * along * s.along[c] + p[1] * across * s.across[c]));
        }
      };
      const auto fit = largest(3, 1);
      place(fit, 0, result.one);
      result.area = .75 * std::sqrt(3.) * fit.scale * fit.scale * along * across;
      if (!(result.area > 1e-12))
        return {};
      constexpr double kBetter = 1.1; // the pair's extent against the triangle's
      if (perPatch > 1 && std::sqrt(12 * s.major) > cell / 4)
        if (const auto pair = largest(4, std::sqrt(.75)); pair.scale > kBetter * fit.scale) {
          place(pair, 0, result.two[0]);
          place(pair, 1, result.two[1]);
          result.pairArea = 1.5 * pair.scale * pair.scale * along * across;
        }
      return result;
    }
  } // namespace

  // SurfaceEmissionCache::mergeDistance, in the surface's own space: what glows
  // in one cell of `cell` size and faces one of six directions becomes one
  // lamp, or a few where it is not one flat patch (split), with the power of
  // all of it (radiance times area, by channel) at its centre of light, as
  // wide as it spreads (shape: up to `perPatch` triangles; one where it has
  // under a twentieth of the strongest's light nearby). A triangle as large as a cell stays itself: it
  // is where its light is. Then the faint ones (under a hundredth of the
  // strongest within eight cells that faces the same way) give their light to
  // that one.
  static void mergeEmitters(const Surface &s, float cell, unsigned perPatch,
                            SurfaceEmissionCache::Reduction &reduction) {
    const size_t count = reduction.size();
    if (count <= 8 || !(cell > 0))
      return;
    const auto coordinate = [](double x) { return int32_t(std::floor(std::clamp(x, -1e9, 1e9))); };
    std::vector<Glowing> parts;
    parts.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      const auto &t = reduction[i];
      Glowing part;
      part.index = i;
      part.center = {};
      for (unsigned v = 0; v < 3; ++v)
        for (unsigned c = 0; c < 3; ++c) {
          part.corners[v][c] = s.vertices[s.indices[t.index * 3 + v]].position[c];
          part.center[c] += part.corners[v][c] / 3;
        }
      const auto &p = part.corners;
      const Double3 n = cross({p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]},
                              {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]});
      part.area = .5 * std::sqrt(dot(n, n));
      if (!(part.area > 0))
        continue;
      part.normal = unit(n);
      for (unsigned c = 0; c < 3; ++c) {
        part.power[c] = part.area * t.radiance[c];
        part.key[c] = coordinate(part.center[c] / cell);
      }
      part.luminous = .2126 * part.power[0] + .7152 * part.power[1] + .0722 * part.power[2];
      const unsigned axis = std::abs(n[0]) >= std::abs(n[1]) ? (std::abs(n[0]) >= std::abs(n[2]) ? 0 : 2)
                                                             : (std::abs(n[1]) >= std::abs(n[2]) ? 1 : 2);
      part.key[3] = 2 * axis + (n[axis] < 0);
      if (part.area > .5 * double(cell) * cell)
        part.key[3] = int32_t(6 + i); // itself
      parts.push_back(part);
    }
    std::sort(parts.begin(), parts.end(),
              [](const Glowing &a, const Glowing &b) { return a.key != b.key ? a.key < b.key : a.index < b.index; });
    std::vector<size_t> ends;
    for (size_t first = 0, end; first < parts.size(); first = end) {
      for (end = first + 1; end < parts.size() && parts[end].key == parts[first].key;)
        ++end;
      split(parts, first, end, cell, 0, ends);
    }
    struct Lamp {
      std::array<int32_t, 4> key;
      SurfaceEmissionCache::Triangle light; // named by its strongest triangle
      Double3 power;
      double area, luminous;
      // As two triangles, where that is better: the other is named by the
      // group's second strongest.
      SurfaceEmissionCache::Triangle pair[2];
      double pairArea = 0;
    };
    std::vector<Lamp> lamps;
    lamps.reserve(ends.size());
    size_t first = 0;
    for (const size_t end : ends) {
      const auto group = std::span<const Glowing>(parts).subspan(first, end - first);
      first = end;
      const auto stronger = [](const Glowing &a, const Glowing &b) {
        return a.luminous != b.luminous ? a.luminous > b.luminous : a.index < b.index;
      };
      const auto &strongest = *std::min_element(group.begin(), group.end(), stronger);
      Lamp lamp{{}, reduction[strongest.index], {}, strongest.area, 0};
      for (const auto &part : group) {
        lamp.luminous += part.luminous;
        for (unsigned c = 0; c < 3; ++c)
          lamp.power[c] += part.power[c];
      }
      if (const auto made = group.size() > 1 ? shape(group, cell, perPatch) : Shape{}; made.area > 0) {
        lamp.light.merged = true;
        lamp.light.corners = made.one;
        lamp.area = made.area;
        if (made.pairArea > 0) {
          const auto &second = *std::min_element(group.begin(), group.end(), [&](const Glowing &a, const Glowing &b) {
            return &a != &strongest && (&b == &strongest || stronger(a, b));
          });
          lamp.pair[0] = lamp.light;
          lamp.pair[1] = reduction[second.index];
          lamp.pair[1].merged = true;
          for (unsigned i = 0; i < 2; ++i)
            lamp.pair[i].corners = made.two[i];
          lamp.pairArea = made.pairArea;
        }
      }
      for (unsigned c = 0; c < 3; ++c)
        lamp.key[c] = coordinate(strongest.center[c] / (8 * double(cell)));
      const auto &n = strongest.normal;
      const unsigned axis = std::abs(n[0]) >= std::abs(n[1]) ? (std::abs(n[0]) >= std::abs(n[2]) ? 0 : 2)
                                                             : (std::abs(n[1]) >= std::abs(n[2]) ? 1 : 2);
      lamp.key[3] = 2 * axis + (n[axis] < 0);
      lamps.push_back(lamp);
    }
    std::sort(lamps.begin(), lamps.end(), [](const Lamp &a, const Lamp &b) {
      return a.key != b.key             ? a.key < b.key
             : a.luminous != b.luminous ? a.luminous > b.luminous
                                        : a.light.index < b.light.index;
    });
    size_t kept = 0, strongest = 0;
    double most = 0;
    for (size_t i = 0; i < lamps.size(); ++i) {
      if (!i || lamps[i].key != lamps[strongest].key) {
        strongest = kept;
        most = lamps[i].luminous;
      } else if (lamps[i].luminous < .01 * most) {
        for (unsigned c = 0; c < 3; ++c)
          lamps[strongest].power[c] += lamps[i].power[c];
        continue;
      } else if (lamps[i].luminous < .05 * most)
        lamps[i].pairArea = 0;
      lamps[kept++] = lamps[i];
    }
    lamps.resize(kept);
    reduction.clear();
    for (auto &lamp : lamps) {
      const bool two = lamp.pairArea > 0;
      for (unsigned i = 0; i < (two ? 2u : 1u); ++i) {
        reduction.push_back(two ? lamp.pair[i] : lamp.light);
        for (unsigned c = 0; c < 3; ++c)
          reduction.back().radiance[c] = float(lamp.power[c] / (two ? lamp.pairArea : lamp.area));
      }
    }
    std::sort(reduction.begin(), reduction.end(), [](const auto &a, const auto &b) { return a.index < b.index; });
  }

  // A surface's luminous triangles. `cached`: through the material's cache of
  // estimates, on the thread that owns the scene. Of a surface with more than
  // `most` triangles that many are read, spread over it, and stand for all.
  static SurfaceEmissionCache::Reduction estimate(const Draw &draw, const std::array<float, 4> &uv,
                                                  const EmissionCoverage &coverage, bool cached, float cell,
                                                  unsigned perPatch, uint32_t most = ~0u) {
    SurfaceEmissionCache::Reduction result;
    const auto &m = *draw.material;
    const auto &s = *draw.surface;
    const auto triangles = uint32_t(s.indices.size() / 3), read = std::min(triangles, most);
    float share = 1; // the surface's area for that of the triangles read
    if (read < triangles) {
      const auto area = [&](uint32_t triangle) {
        const float *p[3];
        for (unsigned v = 0; v < 3; ++v)
          p[v] = s.vertices[s.indices[triangle * 3 + v]].position;
        const Double3 n = cross({p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]},
                                {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]});
        return std::sqrt(dot(n, n));
      };
      double all = 0, of = 0;
      for (uint32_t triangle = 0; triangle < triangles; ++triangle)
        all += area(triangle);
      for (uint32_t i = 0; i < read; ++i)
        of += area(uint32_t(uint64_t(i) * triangles / read));
      share = of > 0 ? float(all / of) : 0;
    }
    for (uint32_t i = 0; i < read; ++i) {
      const auto triangle = uint32_t(uint64_t(i) * triangles / read);
      auto radiance = emission(draw, triangle, uv.data(), coverage.texture, cached);
      for (auto &channel : radiance)
        channel *= share;
      if (coverage.vertex) {
        float alpha = 0;
        for (unsigned v = 0; v < 3; ++v)
          alpha += s.vertices[s.indices[triangle * 3 + v]].color[3] / 3;
        for (auto &channel : radiance)
          channel *= std::clamp(alpha, 0.f, 1.f);
      }
      if (radiance[0] > 0 || radiance[1] > 0 || radiance[2] > 0)
        result.push_back({triangle, radiance, m.emissionTexture ? emissionHistoryKey(draw, triangle) : 0});
    }
    if (s.bonesPerVertex) {
      if (result.size() > skinnedEmitterBudget)
        thinEmitters(s, result);
    } else if (!m.portalRim)
      mergeEmitters(s, cell, perPatch, result);
    return result;
  }

  struct SurfaceEmissionCache::Estimate {
    Draw draw; // its surface only while it is worked on
    // Not held: the cache entry that owns this estimate goes when its surface
    // is gone. Held here, the surfaces of a mesh made anew every frame kept
    // themselves alive, none was asked for again, and every cache by surface
    // grew for as long as the game ran.
    std::weak_ptr<Surface> surface;
    std::array<float, 4> uv{};
    EmissionCoverage coverage;
    float cell = 0;
    uint8_t perPatch = 0;
    std::shared_ptr<const Reduction> result;
    std::atomic<bool> done{false};
  };
  struct SurfaceEmissionCache::Background {
    std::mutex mutex;
    std::condition_variable wake, rest;
    std::deque<std::weak_ptr<Estimate>> jobs; // gone with its cache entry: nothing to do it for
    bool stop = false, busy = false;
    std::atomic<uint64_t> finished{0};
    std::thread thread; // last: it uses the others
    Background() : thread([this] { work(); }) {}
    ~Background() {
      {
        std::lock_guard lock(mutex);
        stop = true;
      }
      wake.notify_all();
      thread.join();
    }
    void work() {
      std::unique_lock lock(mutex);
      for (;;) {
        wake.wait(lock, [&] { return stop || !jobs.empty(); });
        if (stop)
          return;
        const auto job = jobs.front().lock();
        jobs.pop_front();
        if (job) {
          busy = true;
          lock.unlock();
          try {
            job->draw.surface = job->surface.lock();
            job->result = job->draw.surface ? std::make_shared<const Reduction>(estimate(
                                                  job->draw, job->uv, job->coverage, false, job->cell, job->perPatch))
                                            : std::make_shared<const Reduction>();
          } catch (...) {
            job->result = std::make_shared<const Reduction>(); // out of memory: it gives no light
          }
          job->draw = {}; // the texels too
          job->done.store(true, std::memory_order_release);
          finished.fetch_add(1, std::memory_order_release);
          lock.lock();
          busy = false;
        }
        if (jobs.empty())
          rest.notify_all();
      }
    }
  };
  SurfaceEmissionCache::~SurfaceEmissionCache() = default;
  uint64_t SurfaceEmissionCache::finished() const {
    return background ? background->finished.load(std::memory_order_acquire) : 0;
  }
  void SurfaceEmissionCache::wait() const {
    if (!background)
      return;
    std::unique_lock lock(background->mutex);
    background->rest.wait(lock, [&] { return background->jobs.empty() && !background->busy; });
  }
  // The texels emission() reads, for another thread: the renderer frees a
  // texture's own once they are on the graphics card. Of a large one the level
  // of at most 256 x 256.
  static std::shared_ptr<Texture> emissionTexels(const std::shared_ptr<Texture> &source) {
    if (!source)
      return nullptr;
    const Texture *texture = source.get();
    if (texture->encodedSource && !texture->pixels.compressed && texture->pixels.mips.empty() &&
        texture->pixels.preview.empty())
      texture = texture->encodedSource.get();
    const auto &p = texture->pixels;
    auto copy = std::make_shared<Texture>();
    auto &to = copy->pixels;
    to.srgb = p.srgb;
    if (const auto *c = p.compressed.get()) {
      to.width = to.previewWidth = c->previewWidth;
      to.height = to.previewHeight = c->previewHeight;
      to.preview = c->preview;
      to.hdrPreview = c->hdrPreview;
    } else if (p.mips.empty()) {
      to.width = to.previewWidth = p.previewWidth;
      to.height = to.previewHeight = p.previewHeight;
      to.preview = p.preview;
      to.hdrPreview = p.hdrPreview;
    } else {
      size_t level = 0;
      const auto edge = [&](size_t l) { return std::max(p.width, p.height) >> l; };
      while (level + 1 < p.mips.size() && edge(level) > 256 && (p.hdrMips.empty() || level + 1 < p.hdrMips.size()))
        ++level;
      to.width = std::max(p.width >> level, 1u);
      to.height = std::max(p.height >> level, 1u);
      to.mips = {p.mips[level]};
      if (!p.hdrMips.empty())
        to.hdrMips = {p.hdrMips[level]};
    }
    return copy;
  }

  std::shared_ptr<const SurfaceEmissionCache::Reduction> SurfaceEmissionCache::reduce(const Draw &draw,
                                                                                      const std::array<float, 4> &uv) {
    const auto &m = *draw.material;
    const auto coverage = emissionCoverage(draw);
    // The merge cell in the surface's own space, to a power of two: draws of
    // about one size share their estimate.
    int8_t size = INT8_MIN;
    if (mergeDistance > 0 && !draw.surface->bonesPerVertex)
      if (const float scale = std::hypot(draw.model[0], draw.model[1], draw.model[2]); scale > 0)
        size = int8_t(std::clamp(std::round(std::log2(mergeDistance / scale)), -100.f, 100.f));
    const float cell = size == INT8_MIN ? 0 : std::exp2(float(size));
    const auto perPatch = uint8_t(cell > 0 ? std::clamp(lampsPerPatch, 1u, 2u) : 0);
    // Self-illumination also reads the albedo: its texture and tint are part
    // of the entry (the scale is positive, so zero means "off"), as is the
    // albedo when coverage weighs by its alpha.
    const Key key{{m.emission[0], m.emission[1], m.emission[2]},
                  uv,
                  m.wrapU,
                  m.wrapV,
                  m.rows,
                  m.columns,
                  m.fps,
                  m.selfIllumination,
                  {m.selfIllumination ? m.selfIlluminationScale : 0, m.selfIllumination ? m.tint[0] : 0,
                   m.selfIllumination ? m.tint[1] : 0, m.selfIllumination ? m.tint[2] : 0},
                  uint8_t(coverage.texture | coverage.vertex << 1),
                  size,
                  perPatch};
    const std::shared_ptr<Texture> albedo = m.selfIllumination || coverage.texture ? m.texture : nullptr;
    // Dynamic textures: the material's estimates (Material::emissionCache)
    // belong to one image. Once the pixels changed and those estimates are old
    // enough they are dropped; the surfaces' reductions follow.
    const DynamicTextures dynamic(m);
    const auto now = dynamic.any ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (dynamic.any &&
        (!m.emissionSerial || (m.emissionRevision != dynamic.revision &&
                               std::chrono::duration<double>(now - m.emissionMade).count() >= m.emissionKeepSeconds))) {
      m.emissionCache.clear();
      m.emissionRevision = dynamic.revision;
      m.emissionMade = now;
      m.emissionKeepSeconds = dynamicEmissionSeconds;
      ++m.emissionSerial;
    }
    static const auto nothing = std::make_shared<const Reduction>();
    auto &cache = surfaces[draw.surface.get()];
    if (cache.owner.lock() != draw.surface)
      cache = {draw.surface, {}};
    const auto latest = [&]() -> std::shared_ptr<const Reduction> {
      for (auto &[other, entry] : cache.entries)
        if (entry.estimate && entry.estimate->done.load(std::memory_order_acquire)) {
          entry.reduction = cache.latest = entry.estimate->result;
          entry.estimate = nullptr;
        }
      return cache.latest ? cache.latest : nothing;
    };
    bool refresh = false;
    if (const auto found = cache.entries.find(key); found != cache.entries.end()) {
      const auto &entry = found->second;
      if (entry.textured == bool(m.emissionTexture) && entry.texture.lock() == m.emissionTexture &&
          entry.colored == bool(albedo) && entry.albedo.lock() == albedo) {
        if (entry.estimate && entry.estimate->done.load(std::memory_order_acquire)) {
          found->second.reduction = cache.latest = entry.estimate->result;
          found->second.estimate = nullptr;
        }
        if (entry.estimate) {
          ++pending;
          return latest();
        }
        if (!dynamic.any || entry.serial == m.emissionSerial)
          return entry.reduction;
        refresh = true;
      }
    }
    const auto shown = latest();
    // Bound sprite/setting variants without retaining old surfaces or textures.
    if (cache.entries.size() >= 8)
      cache.entries.clear();
    // A few triangles are estimated here, up to a frame's worth of them. (A
    // dynamic texture's texels are only read under its lock, and a portal
    // rim's or a light bridge's estimate is cheap.)
    const size_t triangles = draw.surface->indices.size() / 3;
    constexpr size_t kInPlace = 64, kInPlacePerFrame = 512;
    constexpr size_t kQuick = 128, kQuickLeast = 8, kQuickPerFrame = 512;
    if (mergeDistance > 0 && !dynamic.any && !m.portalRim && !m.solidEnergy &&
        (triangles > kInPlace || estimatedNow + triangles > kInPlacePerFrame)) {
      if (!background)
        background = std::make_shared<Background>();
      auto job = std::make_shared<Estimate>();
      // Only what an estimate reads (emission, emissionHistoryKey): the
      // material may change meanwhile, the surface does not.
      auto material = std::make_shared<Material>();
      material->emissionTexture = emissionTexels(m.emissionTexture);
      material->texture = emissionTexels(albedo);
      std::copy_n(m.emission, 3, material->emission);
      std::copy_n(m.tint, 4, material->tint);
      material->wrapU = m.wrapU;
      material->wrapV = m.wrapV;
      material->rows = m.rows;
      material->columns = m.columns;
      material->fps = m.fps;
      material->selfIllumination = m.selfIllumination;
      material->selfIlluminationScale = m.selfIlluminationScale;
      job->surface = draw.surface;
      job->draw.material = std::move(material);
      job->uv = uv;
      job->coverage = coverage;
      job->cell = cell;
      job->perPatch = perPatch;
      cache.entries.insert_or_assign(
          key, Entry{m.emissionTexture, bool(m.emissionTexture), nullptr, albedo, bool(albedo), m.emissionSerial, job});
      {
        std::lock_guard lock(background->mutex);
        background->jobs.push_back(job);
      }
      background->wake.notify_one();
      ++pending;
      // Until it is done a new surface shines by an estimate from a part of its
      // triangles: a mesh made anew every frame (flames, sparks) is gone before
      // its own is ready, and never gave light. As many as the frame has left.
      if (!cache.latest) {
        const size_t left = kQuickPerFrame - std::min(kQuickPerFrame, quickNow);
        const auto read = uint32_t(std::min(triangles, std::min(kQuick, std::max(left / 4, kQuickLeast))));
        if (read <= left) {
          quickNow += read;
          cache.latest = std::make_shared<const Reduction>(estimate(draw, uv, coverage, true, cell, perPatch, read));
          return cache.latest;
        }
      }
      return shown;
    }
    estimatedNow += triangles;
    const auto result = std::make_shared<const Reduction>(estimate(draw, uv, coverage, true, cell, perPatch));
    if (dynamic.any) {
      // What this cost bounds how soon the material's estimates are remade.
      const auto spent = std::chrono::steady_clock::now() - now;
      m.emissionKeepSeconds = std::max(m.emissionKeepSeconds, 50 * std::chrono::duration<double>(spent).count());
      if (refresh) {
        textureCounters.emissionRefreshes.fetch_add(1, std::memory_order_relaxed);
        textureCounters.emissionRefreshTicks.fetch_add(
            uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(spent).count()), std::memory_order_relaxed);
      }
    }
    cache.entries.insert_or_assign(key, Entry{m.emissionTexture, bool(m.emissionTexture), result, albedo, bool(albedo),
                                              m.emissionSerial, nullptr});
    return result;
  }

  void SurfaceEmissionCache::enable(bool on) {
    enabled = on;
    if (!on) {
      surfaces.clear();
      emitterEntries.clear();
      emitterHint = 0;
    }
  }

  void SurfaceEmissionCache::prune() {
    std::erase_if(surfaces, [](const auto &entry) { return entry.second.owner.expired(); });
    std::erase_if(emitterEntries, [&](const auto &entry) { return entry.second.used != emitterFrame; });
    ++emitterFrame;
    estimatedNow = quickNow = 0;
  }

  void triangleEmitters(const Draw &draw, const SurfaceEmissionCache::Reduction &reduction,
                        std::vector<SphereLight> &out) {
    out.clear();
    out.reserve(reduction.size());
    const float scale = emissionCoverage(draw).scale;
    for (const auto &triangle : reduction) {
      auto radiance = triangle.radiance;
      for (auto &channel : radiance)
        channel *= scale;
      out.push_back(triangleEmitter(draw, triangle.index, radiance, triangle.merged ? &triangle.corners : nullptr));
    }
    // A portal's rim is a new mesh at every step of its animation, of a
    // number of triangles that changes with it (384 to 1200 in Portal 2): as
    // a light a triangle, each new mesh replaced all of the rim's lights,
    // and the light tree matched its whole input again, 13 to 15 ms with
    // 87,000 lights, several times a second while a portal was open. A rim
    // is kept as rimEmitters lights whatever its mesh: each stands for a run
    // of consecutive triangles (the slices of its rings), at the one of most
    // power, with the power of all of them. Their identities and ranks are
    // their places in that list, so a new mesh moves the lights it had.
    if (draw.material->portalRim && !out.empty()) {
      const auto power = [](const SphereLight &light) {
        const float *p = light.corners[0];
        const double a[3] = {light.corners[1][0] - p[0], light.corners[1][1] - p[1], light.corners[1][2] - p[2]},
                     b[3] = {light.corners[2][0] - p[0], light.corners[2][1] - p[1], light.corners[2][2] - p[2]};
        const double x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
        return std::sqrt(x * x + y * y + z * z) *
               (.2126 * light.radiance[0] + .7152 * light.radiance[1] + .0722 * light.radiance[2]);
      };
      const size_t count = out.size();
      std::vector<SphereLight> kept(rimEmitters);
      for (size_t k = 0; k < rimEmitters; ++k) {
        const size_t first = k * count / rimEmitters, end = (k + 1) * count / rimEmitters;
        auto &light = kept[k];
        if (first == end) {
          // Fewer triangles than lights: an unlit one in its place.
          light = out[first];
          std::fill_n(light.radiance, 3, 0.f);
        } else {
          double total = 0, most = -1;
          size_t chosen = first;
          for (size_t i = first; i < end; ++i) {
            const double own = power(out[i]);
            total += own;
            if (own > most) {
              most = own;
              chosen = i;
            }
          }
          light = out[chosen];
          if (most > 0)
            for (auto &channel : light.radiance)
              channel = float(channel * total / most);
        }
        const uint64_t identity[] = {light.group, k, 0x72696d};
        light.id = hashBytes(identity, sizeof(identity));
        light.rank = uint32_t(k);
      }
      out.swap(kept);
      return;
    }
    if (out.size() < 2)
      return;
    const auto &s = *draw.surface;
    std::vector<std::array<float, 3>> centers(reduction.size());
    float low[3], high[3];
    std::fill_n(low, 3, std::numeric_limits<float>::max());
    std::fill_n(high, 3, std::numeric_limits<float>::lowest());
    for (size_t i = 0; i < reduction.size(); ++i) {
      auto &center = centers[i];
      center = {};
      for (unsigned v = 0; v < 3; ++v) {
        const auto &t = reduction[i];
        const float *p = t.merged ? t.corners[v].data() : s.vertices[s.indices[t.index * 3 + v]].position;
        for (unsigned c = 0; c < 3; ++c)
          center[c] += p[c] / 3;
      }
      for (unsigned c = 0; c < 3; ++c) {
        low[c] = std::min(low[c], center[c]);
        high[c] = std::max(high[c], center[c]);
      }
    }
    // 10 bits an axis, interleaved.
    const auto spread = [](uint32_t x) {
      x &= 1023;
      x = (x | x << 16) & 0x030000FF;
      x = (x | x << 8) & 0x0300F00F;
      x = (x | x << 4) & 0x030C30C3;
      return (x | x << 2) & 0x09249249;
    };
    std::vector<std::pair<uint32_t, uint32_t>> codes(reduction.size());
    for (size_t i = 0; i < reduction.size(); ++i) {
      uint32_t code = 0;
      for (unsigned c = 0; c < 3; ++c) {
        const float extent = high[c] - low[c];
        const auto cell = uint32_t(extent > 0 ? std::min(1023.f, (centers[i][c] - low[c]) / extent * 1024) : 0);
        code |= spread(cell) << c;
      }
      codes[i] = {code, uint32_t(i)};
    }
    std::sort(codes.begin(), codes.end());
    for (uint32_t r = 0; r < codes.size(); ++r)
      out[codes[r].second].rank = r;
  }

  std::shared_ptr<const std::vector<SphereLight>>
  SurfaceEmissionCache::emitters(const Draw &draw, const std::shared_ptr<const Reduction> &reduction) {
    // A list a frame may still hold is replaced, not changed.
    const auto make = [&](std::shared_ptr<std::vector<SphereLight>> &lights) {
      if (!lights || lights.use_count() > 1)
        lights = std::make_shared<std::vector<SphereLight>>();
      triangleEmitters(draw, *reduction, *lights);
    };
    if (draw.surface->bonesPerVertex && draw.bones) {
      std::shared_ptr<std::vector<SphereLight>> lights;
      make(lights);
      return lights;
    }
    const Surface *surface = draw.surface.get();
    const uint64_t identity[] = {draw.instanceId, uint64_t(draw.instanceIndex) << 32 | draw.surfaceIndex,
                                 uint64_t(reinterpret_cast<uintptr_t>(surface))};
    auto &entry = emitterEntries[hashBytes(identity, sizeof(identity))];
    const float coverage = emissionCoverage(draw).scale;
    if (entry.reduction != reduction || entry.surface.lock().get() != surface || entry.model != draw.model ||
        entry.coverage != coverage || entry.instanceId != draw.instanceId ||
        entry.instanceIndex != draw.instanceIndex || entry.surfaceIndex != draw.surfaceIndex ||
        entry.doubleSided != draw.doubleSided || (!draw.instanceId && draw.mesh)) {
      entry.reduction = reduction;
      entry.surface = draw.surface;
      entry.model = draw.model;
      entry.coverage = coverage;
      entry.instanceId = draw.instanceId;
      entry.instanceIndex = draw.instanceIndex;
      entry.surfaceIndex = draw.surfaceIndex;
      entry.doubleSided = draw.doubleSided;
      make(entry.lights);
    }
    entry.used = emitterFrame;
    return entry.lights;
  }

  uint64_t emissionHistoryKey(const Draw &draw, uint32_t triangle) {
    const auto &m = *draw.material;
    std::array<uint8_t, 64> bytes{};
    size_t size = 0;
    auto add = [&](const auto &value) {
      auto p = reinterpret_cast<const uint8_t *>(&value);
      std::copy_n(p, sizeof(value), bytes.data() + size);
      size += sizeof(value);
    };
    add(m.emission);
    add(m.wrapU);
    add(m.wrapV);
    add(m.rows);
    add(m.columns);
    add(m.fps);
    if (m.emissionTexture) {
      add(m.emissionTexture->pixels.width);
      add(m.emissionTexture->pixels.height);
      add(m.emissionTexture->pixels.srgb);
    }
    for (unsigned i = 0; i < 3; ++i)
      add(draw.surface->vertices[draw.surface->indices[triangle * 3 + i]].uv);
    return hashBytes(bytes.data(), size);
  }
  void EmissionHistory::begin(uint64_t nextWorld, double seconds, uint32_t nextMode) {
    if (nextWorld != world || nextMode != mode || seconds < time)
      entries.clear();
    alpha = -std::expm1(-std::max(0., seconds - time) / .5);
    world = nextWorld;
    time = seconds;
    mode = nextMode;
    ++sequence;
    rawChange = filteredChange = 0;
  }
  void EmissionHistory::apply(SphereLight &light, uint64_t layout) {
    if (!mode || !light.triangle)
      return;
    if (!(light.radiance[0] > 0 || light.radiance[1] > 0 || light.radiance[2] > 0)) {
      entries.erase(light.id);
      return;
    }
    // World-space geometry changes invalidate correspondence independently of
    // animation. Hash only initialized xyz corners, never structure padding.
    layout ^= hashBytes(light.corners, sizeof(light.corners));
    auto [it, inserted] = entries.try_emplace(light.id);
    auto &entry = it->second;
    if (inserted || entry.layout != layout)
      for (unsigned c = 0; c < 3; ++c)
        entry.raw[c] = entry.filtered[c] = light.radiance[c];
    entry.layout = layout;
    entry.seen = sequence;
    for (unsigned c = 0; c < 3; ++c) {
      const float raw = light.radiance[c], previous = entry.filtered[c];
      rawChange += std::abs(raw - entry.raw[c]);
      if (mode == 1) {
        entry.filtered[c] += float(alpha * (double(raw) - entry.filtered[c]));
        if (std::abs(entry.filtered[c] - raw) <= 1e-5f * std::max(1.f, raw))
          entry.filtered[c] = raw;
      }
      filteredChange += std::abs(entry.filtered[c] - previous);
      entry.raw[c] = raw;
      light.radiance[c] = entry.filtered[c];
    }
  }
  void EmissionHistory::end() {
    std::erase_if(entries, [&](const auto &item) { return item.second.seen != sequence; });
  }
  std::array<float, 3> triangleEmission(const Draw &draw, uint32_t triangle, const float *transform) {
    // A dynamic texture's texels are read under its lock, and its estimates
    // are kept only by SurfaceEmissionCache::reduce, which ages them.
    const auto &m = *draw.material;
    const DynamicTextures dynamic(m);
    return emission(draw, triangle, transform, emissionCoverage(draw).texture, !dynamic.any);
  }
  namespace {
    std::array<float, 3> emission(const Draw &draw, uint32_t triangle, const float *transform, bool textureCoverage,
                                  bool cached) {
      const auto &m = *draw.material;
      if (m.emission[0] == 0 && m.emission[1] == 0 && m.emission[2] == 0)
        return {};
      std::array<float, 3> result{};
      // A portal rim's estimate depends on its vertex colours (the opening and
      // the static), which no material cache entry keys; a SolidEnergy one is
      // the material's (below).
      if (m.portalRim || m.solidEnergy)
        cached = false;
      textureCoverage &= bool(m.texture) && !m.portalRim && !m.solidEnergy;
      if (!m.emissionTexture && !m.selfIllumination && !m.portalRim && !m.solidEnergy && !textureCoverage) {
        std::copy_n(m.emission, 3, result.begin());
        return result;
      }
      const auto &s = *draw.surface;
      float uv[3][2];
      for (unsigned i = 0; i < 3; ++i)
        for (unsigned c = 0; c < 2; ++c)
          uv[i][c] = s.vertices[s.indices[triangle * 3 + i]].uv[c] * transform[c] + transform[c + 2];
      // (One material may be drawn blended and not: the coverage is part of the key.)
      const auto key = cached ? hashBytes(uv, sizeof(uv)) ^ (textureCoverage ? 0x9e3779b97f4a7c15ull : 0) : 0;
      if (cached)
        if (auto it = m.emissionCache.find(key); it != m.emissionCache.end())
          return it->second;
      // Compressed textures keep no decoded mip 0; their <=64x64 preview level is
      // an area-filtered stand-in for these stratified triangle averages.
      struct Map {
        uint32_t width = 0, height = 0;
        const uint8_t *texels = nullptr;
        const float *hdrTexels = nullptr;
        const std::array<float, 256> *channels = nullptr;
        explicit operator bool() const { return width && height && (texels || hdrTexels); }
        // Linear RGB and stored alpha.
        std::array<float, 4> at(size_t index) const {
          if (hdrTexels)
            return {hdrTexels[index], hdrTexels[index + 1], hdrTexels[index + 2], hdrTexels[index + 3]};
          return {(*channels)[texels[index]], (*channels)[texels[index + 1]], (*channels)[texels[index + 2]],
                  texels[index + 3] / 255.f};
        }
      };
      auto open = [](const Texture *texture) {
        Map map;
        if (!texture)
          return map;
        if (texture->encodedSource && !texture->pixels.compressed && texture->pixels.mips.empty() &&
            texture->pixels.preview.empty())
          texture = texture->encodedSource.get();
        const auto &p = texture->pixels;
        const auto *compressed = p.compressed.get();
        const bool usePreview = !compressed && p.mips.empty();
        map.width = compressed ? compressed->previewWidth : usePreview ? p.previewWidth : p.width;
        map.height = compressed ? compressed->previewHeight : usePreview ? p.previewHeight : p.height;
        map.texels = compressed ? (compressed->preview.empty() ? nullptr : compressed->preview.data())
                     : usePreview ? (p.preview.empty() ? nullptr : p.preview.data())
                                  : p.mips[0].data();
        map.hdrTexels = compressed ? (compressed->hdrPreview.empty() ? nullptr : compressed->hdrPreview.data())
                        : usePreview ? (p.hdrPreview.empty() ? nullptr : p.hdrPreview.data())
                                     : (p.hdrMips.empty() ? nullptr : p.hdrMips[0].data());
        map.channels = &linearChannels[p.srgb];
        return map;
      };
      // remixapi_MaterialSolidEnergyEXT (a light bridge): what the sheet adds
      // where seen, G = (2 B D1 + D2 D1) (1 + B.a) x its intensity, averaged
      // once per material over its textures (their scrolls part them, so the
      // time average is the product of the averages) and the same on every
      // triangle: a constant light, which neither the animation nor a rebuilt
      // mesh makes the light tree estimate again. Times the material's emission
      // (the host's light scale; the sheet's look does not use it).
      if (m.solidEnergy) {
        const auto &e = *m.solidEnergy;
        std::call_once(e.meanOnce, [&] {
          auto average = [&](const Texture *texture) {
            std::array<float, 4> sum{};
            const Map map = open(texture);
            if (!map)
              return std::array<float, 4>{1, 1, 1, 1};
            const size_t texels = size_t(map.width) * map.height;
            for (size_t i = 0; i < texels; ++i) {
              const auto v = map.at(i * 4);
              for (unsigned c = 0; c < 4; ++c)
                sum[c] += v[c];
            }
            for (auto &v : sum)
              v /= float(texels);
            return sum;
          };
          // B (1 + B.a) and (1 + B.a) need the base's texels together.
          std::array<float, 3> b{};
          float lift = 0;
          if (const Map base = open(m.texture.get())) {
            const size_t texels = size_t(base.width) * base.height;
            for (size_t i = 0; i < texels; ++i) {
              const auto v = base.at(i * 4);
              for (unsigned c = 0; c < 3; ++c)
                b[c] += v[c] * (1 + v[3]);
              lift += 1 + v[3];
            }
            for (auto &v : b)
              v /= float(texels);
            lift /= float(texels);
          }
          const auto d1 = average(e.detail1.get()), d2 = average(e.detail2.get());
          for (unsigned c = 0; c < 3; ++c)
            e.mean[c] = (2 * b[c] * d1[c] + d2[c] * d1[c] * lift) * e.intensity;
        });
        for (unsigned c = 0; c < 3; ++c)
          result[c] = e.mean[c] * m.emission[c];
        return result;
      }
      // remixapi_MaterialPortalRimEXT: coverage times colour (a x C, as traced
      // rays meet it), at mesh UVs and vertex colours, the noise term h taken
      // at three values around the mean of Portal 2's noise (0.53). At a 4 x 4
      // subset of the samples: a rim's triangles are thin slices of its rings,
      // and a new rim mesh (each step of a portal's opening) is estimated whole
      // on the render thread (all 256: ~40 ms a step for a pair's rims).
      if (m.portalRim) {
        const Map ramp = open(m.portalRim->ramp.get());
        float colour[3][4];
        for (unsigned i = 0; i < 3; ++i) {
          const auto &vertex = s.vertices[s.indices[triangle * 3 + i]];
          std::copy_n(vertex.color, 4, colour[i]);
          std::copy_n(vertex.uv, 2, uv[i]);
        }
        auto smooth = [](float x) { return x * x * (3 - 2 * x); };
        auto saturate = [](float x) { return std::clamp(x, 0.f, 1.f); };
        for (unsigned sample = 0; sample < 16; ++sample) {
          const auto &w = emissionSamples[(sample / 4 * 4 + 2) * 16 + sample % 4 * 4 + 2];
          float u = 0, v = 0, opening = 0, stat = 0;
          for (unsigned i = 0; i < 3; ++i) {
            u += uv[i][0] * w[i];
            v += uv[i][1] * w[i];
            opening += colour[i][0] * w[i];
            stat += colour[i][1] * w[i];
          }
          opening = saturate(opening);
          stat = saturate(stat);
          const float cx = u * 1.075f - .0375f, cy = v * 1.075f - .0375f;
          const float d = std::hypot(2 * cx - 1, 2 * cy - 1), k = smooth(opening), r = k * k;
          const bool inside = d <= r;
          const float e = inside ? saturate((d - r + .3f) / .3f) : 1 - saturate((d - r) * 13.3333f);
          const float edge = e * std::max(saturate(2.5f * k), stat);
          for (const float h : {.42f, .53f, .64f}) {
            const float p = 1 - smooth(saturate((h - edge + .875f) / 1.75f));
            const float q = 1 - smooth(saturate((1 - stat) / h));
            const float level = saturate(edge * p + (inside ? q : 0.f));
            const float x = 1.5f * level * std::sqrt(p) * (.8f * std::pow(std::abs(cy), 1.5f) + .2f);
            const float a = saturate(1.5f * level);
            std::array<float, 4> value{1, 1, 1, 1};
            if (ramp)
              value = ramp.at(4 * std::min(size_t(ramp.width) - 1, size_t(saturate(x) * ramp.width)));
            for (unsigned c = 0; c < 3; ++c)
              result[c] += a * value[c] * m.portalRim->colorScale * m.emission[c] / (16 * 3);
          }
        }
        return result;
      }
      const Map emissive = open(m.emissionTexture.get());
      // remixapi_MaterialInfoSelfIlluminationEXT: the albedo colour (texture and
      // constant; no vertex colours or texture stages here) and the mask.
      // A blended draw's coverage: the albedo texture's alpha.
      const Map albedo = m.selfIllumination || textureCoverage ? open(m.texture.get()) : Map{};
      auto coord = [](float value, uint32_t size, uint8_t wrap) {
        if (wrap == 1)
          value -= std::floor(value);
        else if (wrap == 2) {
          value = std::fmod(std::abs(value), 2.f);
          if (value > 1)
            value = 2 - value;
        }
        return std::min(size - 1, uint32_t(std::clamp(value, 0.f, 1.f) * size));
      };
      // 16x16 stratified area samples, only on cache misses. Black texels count in
      // the average so small masks keep their coverage and do not gain energy.
      // A dynamic texture's estimate, which is made again as its picture
      // changes, takes an 8x8 subset of them.
      bool coarse = (m.emissionTexture && m.emissionTexture->dynamic) ||
                    ((m.selfIllumination || textureCoverage) && m.texture && m.texture->dynamic);
      // A triangle covering a few texels of the maps sampled (a dense mesh's,
      // or any on a compressed texture's <=64x64 preview) has no detail for
      // 256 samples to find: 64 up to 32 texels, 16 up to 4.
      bool sparse = false;
      {
        uint64_t texels = 0;
        for (const Map *map : {&emissive, &albedo})
          if (*map)
            texels = std::max(texels, uint64_t(map->width) * map->height);
        const float area = .5f * std::abs((uv[1][0] - uv[0][0]) * (uv[2][1] - uv[0][1]) -
                                          (uv[2][0] - uv[0][0]) * (uv[1][1] - uv[0][1])) * float(texels);
        if (texels && area <= 32)
          coarse = true;
        if (texels && area <= 4)
          sparse = true;
      }
      const float weight = sparse ? 1.f / 16 : coarse ? 1.f / 64 : 1.f / 256;
      for (size_t sample = 0; sample < emissionSamples.size(); ++sample) {
        if (sparse ? (sample & 3) != 1 || (sample >> 4 & 3) != 1 : coarse && !((sample & 1) && (sample >> 4 & 1)))
          continue;
        const auto &w = emissionSamples[sample];
        float u = 0, v = 0;
        for (unsigned i = 0; i < 3; ++i) {
          u += uv[i][0] * w[i];
          v += uv[i][1] * w[i];
        }
        if ((m.wrapU == 3 && (u < 0 || u > 1)) || (m.wrapV == 3 && (v < 0 || v > 1)))
          continue;
        auto texel = [&](const Map &map) {
          return map.at(4 * (size_t(coord(v, map.height, m.wrapV)) * map.width + coord(u, map.width, m.wrapU)));
        };
        std::array<float, 4> value{1, 1, 1, 1};
        if (emissive)
          value = texel(emissive);
        if (m.selfIllumination) {
          std::array<float, 4> color{1, 1, 1, 1};
          if (albedo)
            color = texel(albedo);
          const float mask = m.selfIllumination == 2 ? color[3] : 1;
          for (unsigned c = 0; c < 3; ++c)
            value[c] = (m.selfIllumination == 3 ? value[3] : value[c]) * mask * m.selfIlluminationScale *
                       std::clamp(color[c] * m.tint[c], 0.f, 1.f);
        }
        const float coverage = textureCoverage && albedo ? texel(albedo)[3] : 1;
        for (unsigned c = 0; c < 3; ++c)
          result[c] += value[c] * coverage * m.emission[c] * weight;
      }
      if (!cached)
        return result;
      // Bound caches for arbitrary animated UVs; eviction affects only CPU work.
      if (m.emissionCache.size() >= 65536)
        m.emissionCache.clear();
      m.emissionCache.emplace(key, result);
      return result;
    }
  } // namespace

  SphereLight triangleEmitter(const Draw &draw, uint32_t triangle, const std::array<float, 3> &radiance,
                              const std::array<std::array<float, 3>, 3> *merged) {
    SphereLight light;
    const uint64_t identity[] = {draw.instanceId ? draw.instanceId
                                                 : uint64_t(reinterpret_cast<uintptr_t>(draw.mesh.get())),
                                 draw.instanceIndex, draw.surfaceIndex, triangle};
    light.id = hashBytes(identity, sizeof(identity));
    light.group = hashBytes(identity, 3 * sizeof(identity[0])) | 1; // never 0 (sphere lights)
    light.triangle = draw.doubleSided ? 2 : 1;
    std::copy(radiance.begin(), radiance.end(), light.radiance);
    const auto &s = *draw.surface;
    for (unsigned i = 0; i < 3; ++i) {
      auto index = s.indices[triangle * 3 + i];
      auto vertex = s.vertices[index];
      if (merged)
        std::copy_n((*merged)[i].begin(), 3, vertex.position);
      if (s.bonesPerVertex && draw.bones) {
        auto original = vertex;
        std::fill_n(vertex.position, 3, 0.f);
        for (unsigned b = 0; b < s.bonesPerVertex; ++b) {
          auto weight = index * s.bonesPerVertex + b;
          const auto &m = (*draw.bones)[s.bones[weight]];
          for (unsigned c = 0; c < 3; ++c)
            vertex.position[c] += s.weights[weight] * (m[c] * original.position[0] + m[4 + c] * original.position[1] +
                                                       m[8 + c] * original.position[2] + m[12 + c]);
        }
      }
      for (unsigned c = 0; c < 3; ++c) {
        const auto &m = draw.model;
        light.corners[i][c] =
            m[c] * vertex.position[0] + m[4 + c] * vertex.position[1] + m[8 + c] * vertex.position[2] + m[12 + c];
        light.position[c] += light.corners[i][c] / 3;
      }
    }
    for (unsigned i = 0; i < 3; ++i)
      light.radius = std::max(light.radius, std::hypot(light.corners[i][0] - light.position[0],
                                                       light.corners[i][1] - light.position[1],
                                                       light.corners[i][2] - light.position[2]));
    return light;
  }
  std::array<float, 3> textureMeanColor(const Texture &texture) {
    std::array<float, 3> mean{};
    if (texture.dynamic)
      return mean;
    const auto &p = texture.pixels;
    const auto *compressed = p.compressed.get();
    const bool usePreview = !compressed && p.mips.empty();
    const size_t texels =
        size_t(compressed ? compressed->previewWidth : usePreview ? p.previewWidth : p.width) *
        (compressed ? compressed->previewHeight : usePreview ? p.previewHeight : p.height);
    const uint8_t *bytes = compressed ? (compressed->preview.empty() ? nullptr : compressed->preview.data())
                           : usePreview ? (p.preview.empty() ? nullptr : p.preview.data())
                                        : p.mips[0].data();
    const float *floats = compressed ? (compressed->hdrPreview.empty() ? nullptr : compressed->hdrPreview.data())
                          : usePreview ? (p.hdrPreview.empty() ? nullptr : p.hdrPreview.data())
                                       : (p.hdrMips.empty() ? nullptr : p.hdrMips[0].data());
    if (!texels || (!bytes && !floats))
      return mean;
    const auto &linear = linearChannels[p.srgb];
    double sum[3] = {};
    for (size_t i = 0; i < texels; ++i)
      for (unsigned c = 0; c < 3; ++c)
        sum[c] += floats ? floats[i * 4 + c] : linear[bytes[i * 4 + c]];
    for (unsigned c = 0; c < 3; ++c)
      mean[c] = float(sum[c] / double(texels));
    return mean;
  }
} // namespace remix::scene
