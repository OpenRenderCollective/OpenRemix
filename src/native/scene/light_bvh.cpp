#include "scene/light_bvh.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <unordered_map>
#include <cstdio>
#include <limits>
#include <numeric>
#include <tuple>

namespace remix::scene {
  namespace {
    double powerScale(const SphereLight &light) {
      if (!light.triangle)
        return double(light.radius) * light.radius;
      double a[3], b[3];
      for (unsigned c = 0; c < 3; ++c) {
        a[c] = double(light.corners[1][c]) - light.corners[0][c];
        b[c] = double(light.corners[2][c]) - light.corners[0][c];
      }
      // (sqrt, not hypot: this runs for every emissive triangle every update.)
      const double x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
      const double area = .5 * std::sqrt(x * x + y * y + z * z);
      return area * light.triangle / (4 * 3.141592653589793);
    }
    // Common 4*pi*pi cancels in every selection probability.
    double lightPower(const SphereLight &light) {
      return powerScale(light) * (.2126 * light.radiance[0] + .7152 * light.radiance[1] + .0722 * light.radiance[2]);
    }
    constexpr double kPi = 3.14159265358979323846;
    struct Cone {
      double axis[3] = {0., 0., 1.};
      double thetaO = kPi, thetaE = kPi;
      bool valid = false;
    };
    Cone omniCone() { return {{0., 0., 1.}, kPi, kPi, true}; }
    Cone makeCone(double ax, double ay, double az, double thetaO, double thetaE) {
      const double len = std::sqrt(ax * ax + ay * ay + az * az);
      if (!(len > 1e-12))
        return omniCone();
      return {{ax / len, ay / len, az / len}, std::clamp(thetaO, 0., kPi), std::clamp(thetaE, 0., kPi), true};
    }
    Cone emitterCone(const SphereLight &light) {
      if (!light.triangle) {
        if (light.coneCos > -1.f)
          return makeCone(light.direction[0], light.direction[1], light.direction[2], 0.,
                          std::acos(std::clamp(double(light.coneCos), -1., 1.)));
        if (light.focus > 0.f)
          return makeCone(light.direction[0], light.direction[1], light.direction[2], 0., .5 * kPi);
        return omniCone();
      }
      if (light.triangle > 1)
        return omniCone();
      double a[3], b[3];
      for (unsigned c = 0; c < 3; ++c) {
        a[c] = double(light.corners[1][c]) - light.corners[0][c];
        b[c] = double(light.corners[2][c]) - light.corners[0][c];
      }
      return makeCone(a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0], 0., .5 * kPi);
    }
    // Refit-invariant cone for split decisions: ignores mutable triangle corners
    // and radiance so refits match fresh builds identically.
    Cone staticCone(const SphereLight &light) {
      if (!light.triangle) {
        if (light.coneCos > -1.f)
          return makeCone(light.direction[0], light.direction[1], light.direction[2], 0.,
                          std::acos(std::clamp(double(light.coneCos), -1., 1.)));
        if (light.focus > 0.f)
          return makeCone(light.direction[0], light.direction[1], light.direction[2], 0., .5 * kPi);
      }
      return omniCone();
    }
    Cone unionCone(Cone a, Cone b) {
      if (!a.valid)
        return b;
      if (!b.valid)
        return a;
      const double thetaE = std::max(a.thetaE, b.thetaE);
      if (a.thetaO >= kPi || b.thetaO >= kPi)
        return omniCone();
      if (b.thetaO > a.thetaO)
        std::swap(a, b);
      const double cosD = std::clamp(a.axis[0] * b.axis[0] + a.axis[1] * b.axis[1] + a.axis[2] * b.axis[2], -1., 1.);
      const double thetaD = std::acos(cosD);
      if (std::min(thetaD + b.thetaO, kPi) <= a.thetaO)
        return {{a.axis[0], a.axis[1], a.axis[2]}, a.thetaO, thetaE, true};
      const double thetaO = .5 * (a.thetaO + thetaD + b.thetaO);
      if (thetaO >= kPi)
        return omniCone();
      const double thetaR = thetaO - a.thetaO;
      double px = b.axis[0] - cosD * a.axis[0], py = b.axis[1] - cosD * a.axis[1], pz = b.axis[2] - cosD * a.axis[2];
      const double plen = std::sqrt(px * px + py * py + pz * pz);
      if (!(plen > 1e-9))
        return {{a.axis[0], a.axis[1], a.axis[2]}, thetaO, thetaE, true};
      px /= plen;
      py /= plen;
      pz /= plen;
      const double ct = std::cos(thetaR), st = std::sin(thetaR);
      return makeCone(a.axis[0] * ct + px * st, a.axis[1] * ct + py * st, a.axis[2] * ct + pz * st, thetaO, thetaE);
    }
    double orientationMeasure(const Cone &c) {
      if (!c.valid || c.thetaO >= kPi)
        return 4. * kPi;
      const double tw = std::min(c.thetaO + c.thetaE, kPi);
      return 2. * kPi * (1. - std::cos(c.thetaO)) +
             .5 * kPi * (2. * tw * std::sin(c.thetaO) - std::cos(c.thetaO - 2. * tw) -
                         2. * c.thetaO * std::sin(c.thetaO) + std::cos(c.thetaO));
    }
    constexpr uint32_t kOmniConeAngles = 0x80018001u;
    uint32_t packConeCos(double cosO, double cosE) {
      const auto pack = [](double v) -> uint16_t {
        const int q = int(std::clamp(std::floor(v * 32767.), -32767., 32767.));
        return uint16_t(int16_t(q));
      };
      return uint32_t(pack(cosO)) | (uint32_t(pack(cosE)) << 16);
    }
    std::pair<double, double> unpackConeCos(uint32_t packed) {
      const int16_t lo = int16_t(packed & 0xffffu);
      const int16_t hi = int16_t(packed >> 16);
      return {std::clamp(double(lo) / 32767., -1., 1.), std::clamp(double(hi) / 32767., -1., 1.)};
    }
    Cone unpackNodeCone(const LightNode &node) {
      if (node.coneAngles == kOmniConeAngles)
        return omniCone();
      const auto [cosO, cosE] = unpackConeCos(node.coneAngles);
      return {{double(node.coneAxis[0]), double(node.coneAxis[1]), double(node.coneAxis[2])},
              std::acos(cosO),
              std::acos(cosE),
              true};
    }
    void storeNodeCone(LightNode &node, const Cone &c) {
      if (!c.valid || c.thetaO + c.thetaE >= kPi - 1e-4) {
        node.coneAxis[0] = 0.f;
        node.coneAxis[1] = 0.f;
        node.coneAxis[2] = 1.f;
        node.coneAngles = kOmniConeAngles;
        return;
      }
      node.coneAxis[0] = float(c.axis[0]);
      node.coneAxis[1] = float(c.axis[1]);
      node.coneAxis[2] = float(c.axis[2]);
      node.coneAngles = packConeCos(std::cos(c.thetaO), std::cos(c.thetaE));
    }
    // A run of leaves' emitter positions, static cone and count, for choosing splits.
    struct Extent {
      float minimum[3] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                          std::numeric_limits<float>::max()};
      float maximum[3] = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                          std::numeric_limits<float>::lowest()};
      Cone cone;
      double count = 0;
      void add(const Extent &other) {
        for (unsigned c = 0; c < 3; ++c) {
          minimum[c] = std::min(minimum[c], other.minimum[c]);
          maximum[c] = std::max(maximum[c], other.maximum[c]);
        }
        cone = unionCone(cone, other.cone);
        count += other.count;
      }
      // Half the box's perimeter, not its area: points on a plane or a line
      // (a row of lamps) still have a size.
      double size() const {
        double d = 0;
        for (unsigned c = 0; c < 3; ++c)
          d += std::max(0., double(maximum[c]) - minimum[c]);
        return d;
      }
    };
    LightEmitter emitterOf(const SphereLight &light) {
      LightEmitter e;
      std::copy_n(light.position, 3, e.positionRadius);
      e.positionRadius[3] = light.radius;
      std::copy_n(light.radiance, 3, e.radiance);
      e.radiance[3] = float(light.triangle);
      std::copy_n(light.direction, 3, e.directionCone);
      e.directionCone[3] = light.coneCos;
      e.shaping[0] = light.softness;
      e.shaping[1] = light.focus;
      // shaping[2] and [3] hold the leaf's power shares (LightNode).
      for (unsigned v = 0; v < 3; ++v)
        std::copy_n(light.corners[v], 3, e.corners[v]);
      // Free in every emitter: the volumetric radiance scale, negated less one
      // for emissive surfaces (group) so the volume pass can scale those and
      // lights apart (volume.glsl volumeEmitterScale; scales are never
      // negative).
      e.corners[1][3] = light.group ? -1 - light.volumetric : light.volumetric;
      // A sphere's corners are free: its IES profile and cookie (slots + 1,
      // 0: none) and its cookie's projection. (A triangle has no free field
      // for a profile; in shaping, the leaf's shares overwrote both slots,
      // which then lit every light with the first profile and cookie.)
      if (!light.triangle) {
        e.corners[1][0] = light.range; // remixapi_LightInfoRangeEXT (light_bvh.glsl rangeWindow)
        e.corners[1][2] = light.carried ? 1.f : 0.f; // light_bvh.glsl carriedLight
        e.corners[2][0] = float(light.ies);
        e.corners[2][1] = float(light.cookie);
        e.corners[2][2] = light.shadowClearance; // light_bvh.glsl clearedEndpoint
        e.corners[2][3] = light.holdDistance;    // light_bvh.glsl heldDistance2
        if (light.cookie) {
          std::copy_n(light.cookieUp, 3, e.corners[0]);
          e.corners[0][3] = light.cookieTan;
        }
      }
      return e;
    }
  } // namespace
  namespace {
    // Emitter order: type, surface draw, spatial rank, identity.
    using Key = std::tuple<uint32_t, uint64_t, uint32_t, uint64_t>;
    Key keyOf(const SphereLight &light) { return {light.triangle, light.group, light.rank, light.id}; }
    bool sameGeometry(const SphereLight &a, const SphereLight &b) {
      bool same = a.coneCos == b.coneCos && a.softness == b.softness && a.focus == b.focus && a.ies == b.ies &&
                  a.cookie == b.cookie && a.cookieTan == b.cookieTan && a.shadowClearance == b.shadowClearance &&
                  a.holdDistance == b.holdDistance && a.range == b.range && a.carried == b.carried &&
                  std::equal(a.cookieUp, a.cookieUp + 3, b.cookieUp) &&
                  std::equal(a.direction, a.direction + 3, b.direction) && a.radius == b.radius &&
                  std::equal(a.position, a.position + 3, b.position);
      for (unsigned v = 0; v < 3; ++v)
        same &= std::equal(a.corners[v], a.corners[v] + 3, b.corners[v]);
      return same;
    }
    bool lit(const SphereLight &light) {
      return light.radiance[0] > 0 || light.radiance[1] > 0 || light.radiance[2] > 0;
    }
    // significance's measures: a light's energy, and its share of the change
    // from its snapshot light (whole when it moved, reshaped, or went on or
    // off; else its radiance's change, at its power).
    double lightEnergy(const SphereLight &light) {
      return (double(light.radiance[0]) + light.radiance[1] + light.radiance[2]) * powerScale(light);
    }
    double lightChange(const SphereLight &now, double newEnergy, const SphereLight &then, double oldEnergy) {
      double difference = 0;
      for (unsigned c = 0; c < 3; ++c)
        difference += std::abs(double(now.radiance[c]) - then.radiance[c]);
      const bool moved = (oldEnergy == 0) != (newEnergy == 0) || !sameGeometry(now, then);
      return moved            ? std::max(oldEnergy, newEnergy)
             : newEnergy > 0 ? difference * newEnergy / (double(now.radiance[0]) + now.radiance[1] + now.radiance[2])
                             : 0;
    }
  } // namespace

  // The update a build is due in: once the lights waiting in the dynamic part
  // (not those of dynamic instances) have come to rest and are enough of the
  // hierarchy to be worth building it for (kSettleShare), or the static part is
  // mostly slots of lights gone for kRetain updates; never sooner than
  // kBuildInterval after the last one.
  uint64_t LightBvh::due(uint64_t oldest, uint64_t newest, uint32_t stale, uint32_t waiting, uint32_t settled) const {
    const bool few = m_emitters.size() <= kSmallBuild;
    const auto enough = [&](uint32_t lights) { return few || uint64_t(lights) * kSettleShare >= m_emitters.size(); };
    if (oldest != ~0ull && enough(waiting)) {
      // When all of them are at rest; sooner (others keep coming) only once
      // those at rest are enough by themselves.
      uint64_t rest = newest + kSettle;
      if (enough(settled))
        rest = std::min(rest, oldest + 4 * kSettle);
      return std::max(m_builtAt + kBuildInterval, rest);
    }
    if (stale > 64 && stale > m_staticReal / 2)
      return m_builtAt + kBuildInterval;
    return ~0ull;
  }

  uint64_t LightBvh::displacedDue(std::span<const SphereLight> input) {
    // Static slots are in key order: the sphere lights come first, in the
    // slots as in m_changed.
    m_displaced.clear();
    uint32_t spheres = 0;
    size_t c = 0;
    for (uint32_t slot = 0; slot < m_staticReal && !m_lights[slot].triangle; ++slot) {
      const SphereLight *light = &m_lights[slot];
      uint64_t stamp = m_stamps[slot];
      if (!input.empty()) {
        while (c < m_changed.size() && m_slotOf[m_changed[c].second] < slot)
          ++c;
        if (c < m_changed.size() && m_slotOf[m_changed[c].second] == slot) {
          light = &input[m_changed[c].first];
          if (!sameGeometry(*light, m_lights[slot]))
            stamp = m_update;
        }
      }
      if (!lit(*light))
        continue;
      ++spheres;
      if (!std::equal(light->position, light->position + 3, m_builtAtPosition[slot].begin()))
        m_displaced.push_back(stamp);
    }
    const size_t enough = m_emitters.size() <= kSmallBuild ? 1 : std::max(2u, spheres / kDisplacedShare);
    if (m_displaced.size() < enough)
      return ~0ull;
    // Once that many of them are at rest (others may go on moving).
    std::nth_element(m_displaced.begin(), m_displaced.begin() + (enough - 1), m_displaced.end());
    return std::max(m_builtAt + kBuildInterval, m_displaced[enough - 1] + kSettle);
  }

  // The input comes a surface draw at a time (a run of one group): the runs
  // are sorted, and each run's emitters placed by rank. Where that does not
  // hold (a group in two runs, ranks that are not 0..n-1), every emitter is
  // sorted: least significant key first (identity, rank, group), a byte at a
  // time, then by type; every pass is stable.
  void LightBvh::sortOrder(std::span<const SphereLight> lights) {
    const size_t count = lights.size();
    m_order.resize(count);
    using Run = SortRun;
    m_runs.clear();
    for (uint32_t i = 0; i < count;) {
      uint32_t j = i + 1;
      if (lights[i].group)
        while (j < count && lights[j].group == lights[i].group && lights[j].triangle == lights[i].triangle)
          ++j;
      m_runs.push_back({lights[i].triangle, lights[i].group, lights[i].group ? 0 : lights[i].id, i, j - i});
      i = j;
    }
    std::sort(m_runs.begin(), m_runs.end(), [](const Run &a, const Run &b) {
      return std::tie(a.triangle, a.group, a.id) < std::tie(b.triangle, b.group, b.id);
    });
    bool placed = true;
    uint32_t out = 0;
    for (size_t r = 0; placed && r < m_runs.size(); ++r) {
      const auto &run = m_runs[r];
      if (r && run.group && run.group == m_runs[r - 1].group && run.triangle == m_runs[r - 1].triangle)
        placed = false; // one group in two runs
      for (uint32_t i = 0; placed && i < run.count; ++i) {
        const uint32_t rank = lights[run.first + i].rank;
        placed = rank < run.count && (run.group || rank == 0);
        if (placed)
          m_order[out + rank] = ~0u;
      }
      for (uint32_t i = 0; placed && i < run.count; ++i) {
        auto &slot = m_order[out + lights[run.first + i].rank];
        placed = slot == ~0u; // ranks are distinct
        slot = run.first + i;
      }
      out += run.count;
    }
    if (placed)
      return;
    std::iota(m_order.begin(), m_order.end(), 0u);
    m_sortKeys.resize(count);
    m_sortSpare.resize(count);
    const auto field = [&](auto value, unsigned bytes) {
      for (size_t i = 0; i < count; ++i)
        m_sortKeys[i] = {uint64_t(value(lights[m_order[i]])), m_order[i]};
      for (unsigned shift = 0; shift < 8 * bytes; shift += 8) {
        size_t counts[257] = {};
        for (const auto &key : m_sortKeys)
          ++counts[((key.first >> shift) & 255) + 1];
        if (std::find(std::begin(counts) + 1, std::end(counts), count) != std::end(counts))
          continue; // every key has this byte
        for (unsigned b = 1; b < 257; ++b)
          counts[b] += counts[b - 1];
        for (const auto &key : m_sortKeys)
          m_sortSpare[counts[(key.first >> shift) & 255]++] = key;
        m_sortKeys.swap(m_sortSpare);
      }
      for (size_t i = 0; i < count; ++i)
        m_order[i] = m_sortKeys[i].second;
    };
    field([](const SphereLight &light) { return light.id; }, 8);
    field([](const SphereLight &light) { return light.rank; }, 4);
    field([](const SphereLight &light) { return light.group; }, 8);
    field([](const SphereLight &light) { return light.triangle; }, 4);
  }

  void LightBvh::setClusterSize(uint32_t size) {
    size = std::max(size, 1u);
    if (size == m_clusterSize)
      return;
    m_clusterSize = size;
    m_nodes.clear(); // the next update builds (Initial)
    m_due = 0;
  }

  void LightBvh::setPowerExponent(float exponent) {
    exponent = std::clamp(exponent, .25f, 1.f);
    if (exponent == m_powerExponent)
      return;
    m_powerExponent = exponent;
    m_nodes.clear();
    m_due = 0;
  }

  void LightBvh::makeClusters(uint32_t begin, uint32_t end) {
    for (uint32_t i = begin; i < end;) {
      uint32_t j = i + 1;
      const auto &first = m_lights[i];
      if (m_clusterSize > 1 && first.group)
        while (j < end && m_lights[j].group == first.group && m_lights[j].triangle == first.triangle)
          ++j;
      // Runs of a surface in nearly equal parts of at most m_clusterSize.
      const uint32_t run = j - i, parts = (run + m_clusterSize - 1) / m_clusterSize;
      for (uint32_t p = 0; p < parts; ++p) {
        const uint32_t from = i + uint32_t(uint64_t(run) * p / parts),
                       to = i + uint32_t(uint64_t(run) * (p + 1) / parts);
        std::array<float, 3> center{};
        Cone clusterCone;
        for (uint32_t e = from; e < to; ++e) {
          for (unsigned c = 0; c < 3; ++c)
            center[c] += m_lights[e].position[c];
          clusterCone = unionCone(clusterCone, staticCone(m_lights[e]));
        }
        for (auto &c : center)
          c /= float(to - from);
        m_clusters.emplace_back(from, to - from);
        m_centers.push_back(center);
        m_coneAngles.push_back(float(clusterCone.valid ? std::min(clusterCone.thetaO + clusterCone.thetaE, kPi) : kPi));
      }
      i = j;
    }
  }

  bool LightBvh::update(std::span<const SphereLight> input, const InputChanges *changes) {
    const auto start = std::chrono::steady_clock::now();
    const uint64_t buildsBefore = builds;
    const auto finish = [&] {
      m_inputSerial = changes ? changes->serial : 0;
      updateMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      if (builds != buildsBefore)
        buildTotalMilliseconds += buildMilliseconds = updateMilliseconds;
    };
    ++m_update;
    m_changing = generation + 1;
    ++g_lightChurn.updates;
    if (bool result; changes && changes->appended ? appendDynamic(input, *changes, result)
                                                  : changes && updateChanged(input, *changes, result)) {
      ++changedOnly;
      appendedOnly += changes->appended != 0;
      finish();
      return result;
    }
    auto phaseStart = start;
    const bool timed = sceneTimings();
    const auto mark = [&](unsigned phase) {
      if (!timed)
        return;
      const auto now = std::chrono::steady_clock::now();
      g_lightChurn.phases[phase] += std::chrono::duration<double, std::milli>(now - phaseStart).count();
      phaseStart = now;
    };
    bool orderChanged = m_orderAppended || input.size() != m_sourceKeys.size();
    m_orderAppended = false;
    for (size_t i = 0; !orderChanged && i < input.size(); ++i)
      orderChanged = m_sourceKeys[i] != std::pair{input[i].id, input[i].triangle};
    if (orderChanged) {
      ++sorts;
      m_sourceKeys.resize(input.size());
      for (size_t i = 0; i < input.size(); ++i)
        m_sourceKeys[i] = {input[i].id, input[i].triangle};
      sortOrder(input);
      m_position.resize(m_order.size());
      for (uint32_t i = 0; i < m_order.size(); ++i)
        m_position[m_order[i]] = i;
    }
    mark(0);
    // In m_input, whose storage (like m_sorted's, swapped with it below) is
    // kept from update to update: megabytes with many emissive triangles.
    auto &lights = m_input;
    lights.resize(input.size());
    for (size_t i = 0; i < m_order.size(); ++i)
      lights[i] = input[m_order[i]];
    mark(1);
    // Sphere lights that changed since the last update, now and before (both
    // lists are sorted with sphere lights first, by identity).
    m_moved.clear();
    m_movedKeys.clear();
    {
      auto zero = [](LightEmitter e) {
        std::fill_n(e.radiance, 3, 0.f);
        return e;
      };
      size_t a = 0, b = 0;
      while (m_moved.size() < kMaxMoved) {
        const bool hasA = a < lights.size() && lights[a].triangle == 0;
        const bool hasB = b < m_sorted.size() && m_sorted[b].triangle == 0;
        if (!hasA && !hasB)
          break;
        if (hasA && hasB && lights[a].id == m_sorted[b].id) {
          if (!(lights[a] == m_sorted[b])) {
            m_moved.push_back({emitterOf(lights[a]), emitterOf(m_sorted[b])});
            m_movedKeys.push_back(keyOf(lights[a]));
          }
          ++a, ++b;
        } else if (hasA && (!hasB || lights[a].id < m_sorted[b].id)) {
          m_movedKeys.push_back(keyOf(lights[a]));
          const auto e = emitterOf(lights[a++]); // switched on
          m_moved.push_back({e, zero(e)});
        } else {
          m_movedKeys.push_back(keyOf(m_sorted[b]));
          const auto e = emitterOf(m_sorted[b++]); // switched off
          m_moved.push_back({zero(e), e});
        }
      }
    }
    const bool unchanged = lights == m_sorted;
    mark(2);
    if (unchanged && !m_forceBuild && (m_deferBuilds || m_update < m_due)) {
      finish();
      return false;
    }
    if (lights.empty()) {
      m_nodes.clear();
      m_parents.clear();
      m_leaves.clear();
      m_emitters.clear();
      m_lights.clear();
      m_stamps.clear();
      m_present.clear();
      m_seen.clear();
      m_dynamicSeen.clear();
      m_split = false;
      m_staticReal = m_dynamicReal = m_staticCount = m_staticNodes = m_staticDepth = 0;
      active = depth = staticLights = dynamicLights = retiredSlots = unlitDynamicSlots = instanceLights = 0;
      tagMovedLeaves();
      m_due = ~0ull;
      m_builtAt = m_update;
      m_structure = m_changing;
      ++builds;
      ++buildReasons[lastBuildReason = Cleared];
      ++visibilityGeneration;
      significance(lights);
      m_sorted.clear();
      mapSlots();
      m_retired = m_stale = 0;
      m_nextStale = ~0ull;
      ++generation;
      finish();
      return true;
    }
    // Absent static lights, those among them gone for kRetain updates, and
    // the update the next of the others goes stale in (an unchanged input
    // skips the matching below until then).
    uint32_t stale = 0;
    uint64_t nextStale = ~0ull;
    Reason reason = m_nodes.empty() ? Initial : None;
    bool geometryChanged = false;
    // Lights without a static slot (indices into lights), merged with the
    // held dynamic ones: per dynamic slot to be, its light (an index into
    // lights, or kHeld | a held dynamic slot whose light is absent), the
    // update its geometry last changed in and the update it was last seen in.
    // Indices, not copies: with many emissive props this runs every frame.
    auto &extraIndex = m_extraIndex;
    auto &source = m_mergeSource;
    auto &extraStamps = m_mergeStamps;
    auto &extraSeen = m_mergeSeen;
    extraIndex.clear();
    source.clear();
    extraStamps.clear();
    extraSeen.clear();
    auto &origin = m_mergeOrigin;
    origin.clear();
    constexpr uint32_t kHeld = 0x80000000u;
    const SphereLight *heldDynamic = m_lights.data() + m_staticCount;
    const auto at = [&](uint32_t k) -> const SphereLight & {
      return source[k] & kHeld ? heldDynamic[source[k] & ~kHeld] : lights[source[k]];
    };
    // The merged dynamic lights as copies (absent ones unlit), for builds.
    const auto materialize = [&] {
      std::vector<SphereLight> out;
      out.reserve(source.size());
      for (uint32_t k = 0; k < source.size(); ++k) {
        out.push_back(at(k));
        if (source[k] & kHeld)
          std::fill_n(out.back().radiance, 3, 0.f);
      }
      return out;
    };
    bool sameKeys = true;
    uint64_t added = 0, addedSurfaces = 0;
    uint64_t oldest = ~0ull, newest = 0;
    uint32_t waiting = 0, settled = 0; // dynamic part lights that are not of dynamic instances, and those at rest
    uint32_t retired = 0, unlitDynamic = 0; // absent static and dynamic lights
    if (reason == None) {
      m_dirty.assign(m_nodes.size(), 0);
      // Static slots are in emitter order, as the input: one pass matches them.
      size_t in = 0;
      for (uint32_t slot = 0; slot < m_staticReal; ++slot) {
        auto &held = m_lights[slot];
        const auto key = keyOf(held);
        while (in < lights.size() && keyOf(lights[in]) < key)
          extraIndex.push_back(uint32_t(in++));
        if (in < lights.size() && keyOf(lights[in]) == key) {
          const auto &light = lights[in++];
          m_seen[slot] = m_update;
          if (!m_present[slot] || !(light == held)) {
            if (!sameGeometry(light, held)) {
              m_stamps[slot] = m_update;
              geometryChanged = true;
            }
            held = light;
            m_emitters[slot] = emitterOf(light);
            m_dirty[m_leaves[slot]] = 1;
            m_present[slot] = 1;
          }
        } else {
          // Gone: the slot stays, unlit, for the light's return. (Updates of
          // only what changed match no static slot: it was last seen in the
          // last update that matched.)
          if (m_present[slot]) {
            m_seen[slot] = m_lastMatched;
            m_present[slot] = 0;
            std::fill_n(held.radiance, 3, 0.f);
            m_emitters[slot] = emitterOf(held);
            m_dirty[m_leaves[slot]] = 1;
          }
          ++retired;
          if (m_update - m_seen[slot] >= kRetain)
            ++stale;
          else
            nextStale = std::min(nextStale, m_seen[slot] + kRetain);
        }
      }
      m_lastMatched = m_update;
      m_retired = retired;
      m_stale = stale;
      m_nextStale = nextStale;
      mark(3);
      for (; in < lights.size(); ++in)
        extraIndex.push_back(uint32_t(in));
      // Dynamic lights are matched to the held ones by key; absent ones keep
      // their slot, unlit, for kRetain updates (props leaving and entering
      // the view must not rebuild the dynamic part each time). A slot only
      // saves a rebuild while no other light comes: a rebuild that happens
      // anyway drops slots gone kRebuildRetain updates (emitters of a mesh
      // made anew each frame, particles, never return to theirs: kept, they
      // would grow the part by a frame's emitters every update), and slots
      // gone kRetain updates force one once they are a quarter of the part.
      const size_t capacity = std::max<size_t>(extraIndex.size(), m_dynamicReal);
      source.reserve(capacity);
      extraStamps.reserve(capacity);
      extraSeen.reserve(capacity);
      uint64_t addedGroup = 0, staleDynamic = 0;
      std::vector<uint32_t> staleSlots;
      for (size_t i = 0, d = 0; i < extraIndex.size() || d < m_dynamicReal;) {
        const bool hasExtra = i < extraIndex.size(), hasHeld = d < m_dynamicReal;
        const SphereLight *light = hasExtra ? &lights[extraIndex[i]] : nullptr;
        if (hasExtra && hasHeld && keyOf(*light) == keyOf(heldDynamic[d])) {
          source.push_back(extraIndex[i]);
          extraStamps.push_back(sameGeometry(*light, heldDynamic[d]) ? m_stamps[m_staticCount + d] : m_update);
          extraSeen.push_back(m_update);
          origin.push_back(uint32_t(d));
          ++i, ++d;
        } else if (hasExtra && (!hasHeld || keyOf(*light) < keyOf(heldDynamic[d]))) {
          source.push_back(extraIndex[i]);
          extraStamps.push_back(m_update);
          extraSeen.push_back(m_update);
          origin.push_back(~0u);
          sameKeys = false;
          ++added;
          addedSurfaces += light->group != addedGroup;
          addedGroup = light->group;
          ++i;
        } else {
          const uint64_t absent = m_update - m_dynamicSeen[d];
          if (absent >= kRebuildRetain)
            staleSlots.push_back(uint32_t(source.size()));
          if (absent >= kRetain)
            ++staleDynamic;
          source.push_back(kHeld | uint32_t(d));
          extraStamps.push_back(m_stamps[m_staticCount + d]);
          extraSeen.push_back(m_dynamicSeen[d]);
          origin.push_back(uint32_t(d));
          ++unlitDynamic;
          ++d;
        }
      }
      mark(4);
      if (unlitDynamic > std::max<size_t>(kCrowded, lights.size())) {
        staleSlots.clear();
        for (uint32_t k = 0; k < source.size(); ++k)
          if (source[k] & kHeld)
            staleSlots.push_back(k);
        sameKeys = false;
      }
      if (!sameKeys || 4 * staleDynamic > source.size()) {
        // Rebuilding: drop the stale slots with it.
        g_lightChurn.removed += staleSlots.size();
        unlitDynamic -= uint32_t(staleSlots.size());
        sameKeys &= staleSlots.empty();
        size_t out = 0;
        for (size_t i = 0, k = 0; i < source.size(); ++i) {
          if (k < staleSlots.size() && staleSlots[k] == i) {
            ++k;
            continue;
          }
          source[out] = source[i];
          extraStamps[out] = extraStamps[i];
          extraSeen[out] = extraSeen[i];
          origin[out] = origin[i];
          ++out;
        }
        origin.resize(out);
        source.resize(out);
        extraStamps.resize(out);
        extraSeen.resize(out);
      }
      for (uint32_t k = 0; k < source.size(); ++k)
        if (!at(k).dynamic) {
          oldest = std::min(oldest, extraStamps[k]);
          newest = std::max(newest, extraStamps[k]);
          ++waiting;
          settled += extraStamps[k] + kSettle <= m_update;
        }
      if (!source.empty() && !m_split)
        reason = FirstDynamic; // the hierarchy gains its dynamic part
      else if (m_deferBuilds)
        reason = None;
      else if (m_update >= due(oldest, newest, stale, waiting, settled))
        reason = oldest != ~0ull && m_update >= due(oldest, newest, 0, waiting, settled) ? Settled : Retired;
      else if (m_update >= displacedDue())
        reason = Settled; // (elsewhere than the static part has them)
      if (reason == None && m_forceBuild)
        reason = Settled;
      if (reason == None && unchanged) {
        m_due = std::min({due(oldest, newest, stale, waiting, settled), displacedDue(), nextStale});
        finish();
        return false;
      }
      if (reason == None) {
        if (sameKeys) {
          for (uint32_t k = 0; k < source.size(); ++k) {
            const size_t slot = m_staticCount + k;
            auto &kept = m_lights[slot];
            if (source[k] & kHeld) {
              // Absent: unlit in its slot.
              if (kept.radiance[0] != 0 || kept.radiance[1] != 0 || kept.radiance[2] != 0) {
                std::fill_n(kept.radiance, 3, 0.f);
                m_emitters[slot] = emitterOf(kept);
                m_dirty[m_leaves[slot]] = 1;
              }
              continue;
            }
            const auto &light = lights[source[k]];
            if (light == kept)
              continue;
            if (extraStamps[k] != m_stamps[slot])
              geometryChanged = m_dynamicMoved = true;
            kept = light;
            m_stamps[slot] = extraStamps[k];
            m_emitters[slot] = emitterOf(light);
            m_dirty[m_leaves[slot]] = 1;
          }
        } else {
          ++g_lightChurn.rebuilds;
          g_lightChurn.added += added;
          g_lightChurn.addedSurfaces += addedSurfaces;
          auto merged = materialize();
          m_lights.resize(m_staticCount);
          m_stamps.resize(m_staticCount);
          m_dynamicReal = uint32_t(merged.size());
          m_lights.insert(m_lights.end(), merged.begin(), merged.end());
          m_stamps.insert(m_stamps.end(), extraStamps.begin(), extraStamps.end());
          buildDynamic(true, origin, false);
          ++dynamicBuilds;
          geometryChanged = true;
        }
        m_dynamicSeen.swap(extraSeen);
        mark(5);
        for (size_t i = m_nodes.size(); i-- > 0;)
          if (m_dirty[i]) {
            bounds(uint32_t(i));
            if (i)
              m_dirty[m_parents[i]] = 1;
          }
        regroup();
        ++refits;
        mark(6);
      }
    }
    if (reason != None) {
      // Lights at rest go to the static part; those of dynamic instances and
      // those that appeared or moved lately form the dynamic part.
      // Absent lights not yet stale keep their slots (unlit, at rest).
      struct Placed {
        SphereLight light;
        uint64_t stamp, seen;
      };
      std::vector<Placed> statics, dynamics;
      const auto place = [&](const SphereLight &light, uint64_t stamp, uint64_t seen) {
        (!light.dynamic && m_update - stamp >= kSettle ? statics : dynamics).push_back({light, stamp, seen});
      };
      if (reason == Initial) {
        for (const auto &light : lights)
          place(light, light.dynamic ? m_update : m_update - kSettle, m_update);
      } else {
        // (Unless nearly all of the part is absent, less than a sixteenth of
        // it there: the last level's lights, which
        // do not return. Kept, they were 123,000 unlit slots among a level's
        // 225,000 lights for as long as it was played: every update that
        // compares or uploads all the lights took half as long again.)
        uint32_t present = 0;
        for (uint32_t slot = 0; slot < m_staticReal; ++slot)
          present += m_present[slot] != 0;
        const bool left = m_staticReal > 64 && uint64_t(present) * 16 < m_staticReal;
        for (uint32_t slot = 0; slot < m_staticReal; ++slot)
          if (m_present[slot])
            place(m_lights[slot], m_stamps[slot], m_update);
          else if (!left && m_update - m_seen[slot] < kRetain)
            statics.push_back({m_lights[slot], m_stamps[slot], m_seen[slot]});
        const auto extra = materialize();
        for (size_t i = 0; i < extra.size(); ++i)
          place(extra[i], extraStamps[i], extraSeen[i]);
        const auto byKey = [](const auto &a, const auto &b) { return keyOf(a.light) < keyOf(b.light); };
        std::stable_sort(statics.begin(), statics.end(), byKey);
        std::stable_sort(dynamics.begin(), dynamics.end(), byKey);
      }
      std::vector<SphereLight> parts[2];
      std::vector<uint64_t> stamps[2], seen[2];
      for (unsigned part = 0; part < 2; ++part)
        for (auto &placed : part ? dynamics : statics) {
          parts[part].push_back(placed.light);
          stamps[part].push_back(placed.stamp);
          seen[part].push_back(placed.seen);
        }
      build(std::move(parts[0]), std::move(stamps[0]), std::move(seen[0]), std::move(parts[1]), std::move(stamps[1]),
            std::move(seen[1]), reason);
      geometryChanged = true;
      retired = stale = 0;
      nextStale = ~0ull;
      for (uint32_t slot = 0; slot < m_staticReal; ++slot)
        if (!m_present[slot]) {
          ++retired;
          nextStale = std::min(nextStale, m_seen[slot] + kRetain);
        }
      m_lastMatched = m_update;
      m_retired = retired;
      m_stale = stale;
      m_nextStale = nextStale;
      oldest = ~0ull, newest = 0;
      waiting = settled = 0;
      for (uint32_t i = 0; i < m_dynamicReal; ++i)
        if (!m_lights[m_staticCount + i].dynamic) {
          oldest = std::min(oldest, m_stamps[m_staticCount + i]);
          newest = std::max(newest, m_stamps[m_staticCount + i]);
          ++waiting;
          settled += m_stamps[m_staticCount + i] + kSettle <= m_update;
        }
    }
    if (geometryChanged)
      ++visibilityGeneration;
    m_due = std::min({due(oldest, newest, stale, waiting, settled), displacedDue(), nextStale});
    mark(7);
    active = instanceLights = 0;
    for (const auto &light : m_lights)
      active += lit(light);
    for (const auto &light : lights)
      instanceLights += light.dynamic;
    if (reason != None) {
      unlitDynamic = 0;
      for (const auto seen : m_dynamicSeen)
        unlitDynamic += seen != m_update;
    }
    retiredSlots = retired;
    unlitDynamicSlots = unlitDynamic;
    g_lightChurn.unlit = unlitDynamic;
    staticLights = m_staticReal - retired;
    dynamicLights = m_dynamicReal - unlitDynamic;
    mark(8);
    significance(lights);
    m_sorted.swap(lights);
    mapSlots();
    tagMovedLeaves();
    mark(9);
    ++generation;
    finish();
    return true;
  }

  // An update the full one would make with the same result, reading only the
  // changed input: with the same lights in the same places nothing joins or
  // leaves either part, so the matching, the counts and the comparison with
  // the significance snapshot each change by the changed lights alone. What
  // an update can do only by comparing everything (a light arriving,
  // leaving or changing identity, a build due, slots going stale) makes it
  // decline before changing anything.
  bool LightBvh::updateChanged(std::span<const SphereLight> input, const InputChanges &changes, bool &result) {
    if (!m_inputSerial || changes.previous != m_inputSerial || input.size() != m_sorted.size() ||
        m_position.size() != input.size() || m_slotOf.size() != input.size() || m_nodes.empty() ||
        !m_significanceValid || (!m_deferBuilds && m_update >= m_nextStale))
      return false;
    auto phaseStart = std::chrono::steady_clock::now();
    const bool timed = sceneTimings();
    const auto mark = [&](unsigned phase) {
      if (!timed)
        return;
      const auto now = std::chrono::steady_clock::now();
      g_lightChurn.phases[phase] += std::chrono::duration<double, std::milli>(now - phaseStart).count();
      phaseStart = now;
    };
    // The lights that differ, by sorted position; each must be the same light
    // (identity, type, surface, rank, dynamic flag) in a slot.
    m_changed.clear();
    for (const auto &[first, end] : changes.ranges) {
      if (first > end || end > input.size())
        return false;
      for (uint32_t i = first; i < end; ++i) {
        const uint32_t p = m_position[i];
        const auto &light = input[i], &held = m_sorted[p];
        if (keyOf(light) != keyOf(held) || light.dynamic != held.dynamic || m_slotOf[p] == ~0u)
          return false;
        if (!(light == held))
          m_changed.emplace_back(i, p);
      }
    }
    std::sort(m_changed.begin(), m_changed.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
    m_changed.erase(std::unique(m_changed.begin(), m_changed.end()), m_changed.end());
    mark(1);
    if (m_changed.empty()) {
      if (!m_deferBuilds && m_update >= m_due)
        return false;
      m_moved.clear();
      m_movedKeys.clear();
      result = false;
      return true;
    }
    // The dynamic part as the full update weighs it: its stale slots, and
    // when its lights (those not of dynamic instances) came to rest, their
    // stamps as this update leaves them.
    uint32_t staleDynamic = 0;
    for (uint32_t d = 0; d < m_dynamicReal; ++d)
      if (!m_dynamicPresent[d] && m_update - m_dynamicSeen[d] >= kRetain)
        ++staleDynamic;
    if (4 * staleDynamic > m_dynamicReal || (m_dynamicReal && !m_split))
      return false;
    uint64_t oldest = ~0ull, newest = 0;
    uint32_t waiting = 0, settled = 0;
    {
      size_t c = 0;
      for (uint32_t d = 0; d < m_dynamicReal; ++d) {
        const uint32_t slot = m_staticCount + d;
        uint64_t stamp = m_stamps[slot];
        while (c < m_changed.size() && m_slotOf[m_changed[c].second] < slot)
          ++c;
        // (Changed dynamic slots, in sorted order as the slots are.)
        if (c < m_changed.size() && m_slotOf[m_changed[c].second] == slot &&
            !sameGeometry(input[m_changed[c].first], m_lights[slot]))
          stamp = m_update;
        if (!m_lights[slot].dynamic) {
          oldest = std::min(oldest, stamp);
          newest = std::max(newest, stamp);
          ++waiting;
          settled += stamp + kSettle <= m_update;
        }
      }
    }
    if (!m_deferBuilds &&
        (m_update >= due(oldest, newest, m_stale, waiting, settled) || m_update >= displacedDue(input)))
      return false;
    mark(2);

    // Sphere lights that changed, now and before (in sorted order: spheres first).
    m_moved.clear();
    m_movedKeys.clear();
    for (const auto &[i, p] : m_changed)
      if (m_sorted[p].triangle == 0 && m_moved.size() < kMaxMoved) {
        m_moved.push_back({emitterOf(input[i]), emitterOf(m_sorted[p])});
        m_movedKeys.push_back(keyOf(m_sorted[p]));
      }
    // The changed lights into the sorted input and their slots.
    bool geometryChanged = false;
    m_replaced.clear();
    m_refit.clear();
    if (m_refitMarks.size() != m_nodes.size())
      m_refitMarks.assign(m_nodes.size(), 0);
    for (const auto &[i, p] : m_changed) {
      m_replaced.push_back(m_sorted[p]);
      const auto &light = m_sorted[p] = input[i];
      const uint32_t slot = m_slotOf[p];
      if (!sameGeometry(light, m_lights[slot])) {
        m_stamps[slot] = m_update;
        geometryChanged = true;
        m_dynamicMoved |= slot >= m_staticCount;
      }
      active += uint32_t(lit(light)) - uint32_t(lit(m_lights[slot]));
      m_lights[slot] = light;
      m_emitters[slot] = emitterOf(light);
      // The leaf and its ancestors, each once.
      for (uint32_t node = m_leaves[slot]; !m_refitMarks[node];) {
        m_refitMarks[node] = 1;
        m_refit.push_back(node);
        if (!node)
          break;
        node = m_parents[node];
      }
    }
    for (uint32_t d = 0; d < m_dynamicReal; ++d)
      if (m_dynamicPresent[d])
        m_dynamicSeen[d] = m_update;
    m_lastMatched = m_update;
    mark(5);
    // Children follow their parents in node order.
    std::sort(m_refit.begin(), m_refit.end(), std::greater<>());
    for (const uint32_t node : m_refit) {
      bounds(node);
      m_refitMarks[node] = 0;
    }
    regroup();
    ++refits;
    mark(6);
    if (geometryChanged)
      ++visibilityGeneration;
    m_due = std::min({due(oldest, newest, m_stale, waiting, settled), displacedDue(), m_nextStale});

    // significance: each changed light's energy and share of the change.
    for (size_t k = 0; k < m_changed.size(); ++k) {
      const uint32_t p = m_changed[k].second;
      const auto &now = m_sorted[p];
      const double newEnergy = lightEnergy(now);
      const uint32_t s = m_snapshotOf[p];
      const double change =
          s != ~0u ? lightChange(now, newEnergy, m_temporalLights[s], m_temporalEnergies[s]) : newEnergy;
      m_changedEnergy += change - m_lightChanges[p];
      m_lightChanges[p] = change;
      m_inputEnergy += newEnergy - m_lightEnergies[p];
      m_lightEnergies[p] = newEnergy;
    }
    snapshotIfChanged();
    tagMovedLeaves();
    mark(9);
    ++generation;
    result = true;
    return true;
  }

  void LightBvh::snapshotIfChanged() {
    if (m_changedEnergy <= .25 * std::max(m_snapshotEnergy, m_inputEnergy))
      return;
    ++lightingGeneration;
    ++g_lightChurn.snapshots;
    snapshot();
  }

  void LightBvh::snapshot() {
    m_temporalLights = m_sorted;
    m_temporalEnergies = m_lightEnergies;
    std::fill(m_lightChanges.begin(), m_lightChanges.end(), 0.);
    std::iota(m_snapshotOf.begin(), m_snapshotOf.end(), 0u);
    m_changedEnergy = 0;
    m_snapshotEnergy = m_inputEnergy;
  }

  bool LightBvh::appendDynamic(std::span<const SphereLight> input, const InputChanges &changes, bool &result) {
    const size_t prefix = m_sorted.size();
    const uint32_t count = changes.appended;
    if (!m_inputSerial || changes.previous != m_inputSerial || input.size() != prefix + count || !m_split ||
        m_nodes.empty() || m_order.size() != prefix || m_sourceKeys.size() != prefix ||
        m_dynamicPresent.size() != m_dynamicReal || m_dynamicSeen.size() != m_dynamicReal)
      return false;
    // Emitters of surfaces with keys of their own: none takes a static slot
    // now. (Those of dynamic instances never take a static slot; the others
    // wait in the dynamic part as lights that appear in any other update
    // do.) One that returns to a dynamic slot it left (the gather let go of
    // its run, and it is drawn again) takes the place of that unlit slot,
    // which goes: declined, it was an update that compared, ordered and
    // uploaded every light, 30 ms with 350,000 of them, each time a surface
    // returned after half a minute away.
    const auto appended = input.subspan(prefix);
    auto &order = m_extraIndex;
    order.resize(count);
    std::iota(order.begin(), order.end(), 0u);
    for (const auto &light : appended)
      if (!light.triangle || !light.group)
        return false;
    std::sort(order.begin(), order.end(),
              [&](uint32_t a, uint32_t b) { return keyOf(appended[a]) < keyOf(appended[b]); });
    const SphereLight *heldDynamic = m_lights.data() + m_staticCount;
    std::vector<uint8_t> &returned = m_returned;
    returned.assign(m_dynamicReal, 0);
    for (uint32_t k = 0, d = 0; k < count; ++k) {
      const auto key = keyOf(appended[order[k]]);
      if (k && keyOf(appended[order[k - 1]]) == key)
        return false;
      const auto slot = std::lower_bound(m_lights.begin(), m_lights.begin() + m_staticReal, key,
                                         [](const SphereLight &light, const Key &k) { return keyOf(light) < k; });
      if (slot != m_lights.begin() + m_staticReal && keyOf(*slot) == key)
        return false;
      while (d < m_dynamicReal && keyOf(heldDynamic[d]) < key)
        ++d;
      if (d < m_dynamicReal && keyOf(heldDynamic[d]) == key) {
        if (m_dynamicPresent[d])
          return false;
        returned[d] = 1;
      }
    }
    // The lights that were there (declines before changing anything).
    auto phaseStart = std::chrono::steady_clock::now();
    const bool timed = sceneTimings();
    const auto mark = [&](unsigned phase) {
      if (!timed)
        return;
      const auto now = std::chrono::steady_clock::now();
      g_lightChurn.append[phase] += std::chrono::duration<double, std::milli>(now - phaseStart).count();
      phaseStart = now;
    };
    bool changed = false;
    const uint64_t refitsBefore = refits, visibilityBefore = visibilityGeneration;
    const uint64_t lightingBefore = lightingGeneration;
    if (!updateChanged(input.first(prefix), changes, changed))
      return false;
    mark(0);

    // The dynamic part with the appended lights, in key order. As a rebuild
    // by the full update does, it lets go of slots gone kRebuildRetain updates.
    // In place: the lights that stay move to their new slots (copies of the
    // whole part, twice, were half of what an arriving panel cost).
    const uint32_t before = m_dynamicReal;
    std::vector<uint32_t> movedTo(before, ~0u), slotOfAppended(count);
    uint32_t next = 0, removed = 0, unlit = 0, total = 0;
    uint64_t addedSurfaces = 0, addedGroup = 0;
    const auto take = [&](const Key *limit) {
      for (; next < count && (!limit || keyOf(appended[order[next]]) < *limit); ++next) {
        const auto &light = appended[order[next]];
        slotOfAppended[order[next]] = total++;
        addedSurfaces += light.group != addedGroup;
        addedGroup = light.group;
      }
    };
    for (uint32_t d = 0; d < before; ++d) {
      const auto key = keyOf(heldDynamic[d]);
      take(&key);
      if (returned[d] || (!m_dynamicPresent[d] && m_update - m_dynamicSeen[d] >= kRebuildRetain)) {
        ++removed;
        continue;
      }
      movedTo[d] = total++;
      if (m_dynamicPresent[d])
        m_dynamicSeen[d] = m_update;
      else
        ++unlit;
    }
    take(nullptr);
    // (Slots that stay keep their order: those moving down go first to last,
    // those moving up last to first, and none is written before it is read.)
    const auto move = [&](auto &values, size_t base) {
      values.resize(base + std::max(before, total));
      for (uint32_t d = 0; d < before; ++d)
        if (movedTo[d] < d)
          values[base + movedTo[d]] = values[base + d];
      for (uint32_t d = before; d-- > 0;)
        if (movedTo[d] != ~0u && movedTo[d] > d)
          values[base + movedTo[d]] = values[base + d];
      values.resize(base + total);
    };
    move(m_lights, m_staticCount);
    move(m_stamps, m_staticCount);
    move(m_dynamicSeen, 0);
    move(m_dynamicPresent, 0);
    std::vector<uint32_t> origin(total, ~0u);
    for (uint32_t d = 0; d < before; ++d)
      if (movedTo[d] != ~0u)
        origin[movedTo[d]] = d;
    for (uint32_t k = 0; k < count; ++k) {
      const uint32_t slot = slotOfAppended[k];
      m_lights[m_staticCount + slot] = appended[k];
      m_stamps[m_staticCount + slot] = m_update;
      m_dynamicSeen[slot] = m_update;
      m_dynamicPresent[slot] = 1;
    }
    m_dynamicReal = total;
    m_dirty.assign(m_nodes.size(), 0);
    mark(1);
    buildDynamic(false, origin, true);
    if (timed) {
      g_lightChurn.append[2] += m_clusterMilliseconds;
      g_lightChurn.append[3] -= m_clusterMilliseconds;
    }
    mark(3);
    bounds(0);
    mark(4);
    ++dynamicBuilds;
    // One refit and one change of geometry, as the full update counts them.
    refits = refitsBefore + 1;
    visibilityGeneration = visibilityBefore + 1;
    {
      uint64_t oldest = ~0ull, newest = 0;
      uint32_t waiting = 0, settled = 0;
      for (uint32_t d = 0; d < m_dynamicReal; ++d)
        if (!m_lights[m_staticCount + d].dynamic) {
          oldest = std::min(oldest, m_stamps[m_staticCount + d]);
          newest = std::max(newest, m_stamps[m_staticCount + d]);
          ++waiting;
          settled += m_stamps[m_staticCount + d] + kSettle <= m_update;
        }
      m_due = std::min({due(oldest, newest, m_stale, waiting, settled), displacedDue(), m_nextStale});
    }
    ++g_lightChurn.rebuilds;
    g_lightChurn.added += count;
    g_lightChurn.addedSurfaces += addedSurfaces;
    g_lightChurn.removed += removed;
    for (auto &slot : m_slotOf)
      if (slot != ~0u && slot >= m_staticCount)
        slot = m_staticCount + movedTo[slot - m_staticCount];

    // The sorted input, the significance and the counts, by the appended lights.
    m_position.resize(input.size());
    for (uint32_t k = 0; k < count; ++k) {
      const uint32_t index = uint32_t(prefix) + order[k];
      const auto &light = input[index];
      m_position[index] = uint32_t(m_sorted.size());
      m_sorted.push_back(light);
      m_order.push_back(index);
      m_slotOf.push_back(m_staticCount + slotOfAppended[order[k]]);
      const double energy = lightEnergy(light);
      m_lightEnergies.push_back(energy);
      m_lightChanges.push_back(energy);
      m_snapshotOf.push_back(~0u);
      m_changedEnergy += energy;
      m_inputEnergy += energy;
      active += lit(light);
    }
    for (const auto &light : appended)
      m_sourceKeys.push_back({light.id, light.triangle});
    m_orderAppended = true;
    m_lastMatched = m_update;
    for (const auto &light : appended)
      instanceLights += light.dynamic;
    unlitDynamicSlots = unlit;
    g_lightChurn.unlit = unlit;
    dynamicLights = m_dynamicReal - unlit;
    // One comparison with the snapshot for the whole update: a snapshot the
    // lights that were there already made is of the appended ones too.
    if (lightingGeneration != lightingBefore)
      snapshot();
    else
      snapshotIfChanged();
    if (!changed)
      ++generation;
    mark(5);
    ++g_lightChurn.appends;
    result = true;
    return true;
  }

  // Record each stationary static moved sphere light's LightBVH leaf index in
  // the unused sphere field current.corners[1][1] (~0u when dynamic or moved in
  // space) so localHistoryConfidence can PVS-cull flickering lights in unseen rooms.
  void LightBvh::tagMovedLeaves() {
    constexpr uint32_t kNone = ~0u;
    for (size_t k = 0; k < m_moved.size(); ++k) {
      uint32_t leaf = kNone;
      const auto &cur = m_moved[k].current;
      const auto &prev = m_moved[k].previous;
      const bool samePlace = std::equal(cur.positionRadius, cur.positionRadius + 4, prev.positionRadius);
      if (samePlace && m_staticReal > 0 && m_leaves.size() >= m_staticReal) {
        const auto &targetKey = m_movedKeys[k];
        const auto it = std::lower_bound(m_lights.begin(), m_lights.begin() + m_staticReal, targetKey,
                                         [](const SphereLight &light, const Key &key) { return keyOf(light) < key; });
        if (it != m_lights.begin() + m_staticReal && keyOf(*it) == targetKey) {
          const uint32_t slot = uint32_t(it - m_lights.begin());
          const uint32_t node = m_leaves[slot];
          if (node < m_staticNodes)
            leaf = node;
        }
      }
      std::memcpy(&m_moved[k].current.corners[1][1], &leaf, sizeof(uint32_t));
    }
  }

  void LightBvh::mapSlots() {
    // Static slots and the dynamic ones are each in key order, as is the
    // sorted input: one merge.
    const auto count = uint32_t(m_sorted.size());
    m_slotOf.assign(count, ~0u);
    m_dynamicPresent.assign(m_dynamicReal, 0);
    uint32_t s = 0, d = 0;
    for (uint32_t p = 0; p < count; ++p) {
      const auto key = keyOf(m_sorted[p]);
      while (s < m_staticReal && keyOf(m_lights[s]) < key)
        ++s;
      if (s < m_staticReal && keyOf(m_lights[s]) == key) {
        m_slotOf[p] = s++;
        continue;
      }
      while (d < m_dynamicReal && keyOf(m_lights[m_staticCount + d]) < key)
        ++d;
      if (d < m_dynamicReal && keyOf(m_lights[m_staticCount + d]) == key) {
        m_slotOf[p] = m_staticCount + d;
        m_dynamicPresent[d++] = 1;
      }
    }
  }

  // Tiny animated-emission fluctuations still update the GPU light data, but
  // must not keep every local-light filter/cache permanently in fast response.
  // Compare against the last significant snapshot, not the preceding frame,
  // so gradual ramps eventually cross the threshold too. A light that moved,
  // reshaped, appeared or went counts with its whole power: one animated or
  // carried light among many (a blinking siren, a bot's flashlight) must not
  // reset the local denoiser every frame, while a dominant one still does.
  // This is a scene-wide fast-response switch, not a per-emitter filter.
  void LightBvh::significance(const std::vector<SphereLight> &sorted) {
    // (A snapshot taken of an input with appended lights is not in key order.)
    if (!std::is_sorted(m_temporalLights.begin(), m_temporalLights.end(),
                        [](const SphereLight &a, const SphereLight &b) { return keyOf(a) < keyOf(b); })) {
      std::vector<uint32_t> byKey(m_temporalLights.size());
      std::iota(byKey.begin(), byKey.end(), 0u);
      std::sort(byKey.begin(), byKey.end(), [&](uint32_t a, uint32_t b) {
        return keyOf(m_temporalLights[a]) < keyOf(m_temporalLights[b]);
      });
      std::vector<SphereLight> lights(byKey.size());
      std::vector<double> energies(byKey.size());
      for (size_t i = 0; i < byKey.size(); ++i) {
        lights[i] = m_temporalLights[byKey[i]];
        energies[i] = m_temporalEnergies[byKey[i]];
      }
      m_temporalLights.swap(lights);
      m_temporalEnergies.swap(energies);
    }
    const auto &before = m_temporalLights;
    double changed = 0, totalOld = 0, totalNew = 0;
    // Energies of the input (kept with it if it becomes the snapshot) and of
    // the snapshot: one powerScale per light. Each light's share of the
    // change and its snapshot light are kept for updateChanged.
    auto &energies = m_energyScratch;
    energies.resize(sorted.size());
    m_lightChanges.assign(sorted.size(), 0);
    m_snapshotOf.assign(sorted.size(), ~0u);
    size_t a = 0, b = 0;
    while (a < sorted.size() || b < before.size()) {
      if (a < sorted.size() && b < before.size() && keyOf(sorted[a]) == keyOf(before[b])) {
        const double newEnergy = energies[a] = lightEnergy(sorted[a]), oldEnergy = m_temporalEnergies[b];
        const double change = lightChange(sorted[a], newEnergy, before[b], oldEnergy);
        m_lightChanges[a] = change;
        m_snapshotOf[a] = uint32_t(b);
        changed += change;
        totalOld += oldEnergy;
        totalNew += newEnergy;
        ++a, ++b;
      } else if (a < sorted.size() && (b == before.size() || keyOf(sorted[a]) < keyOf(before[b]))) {
        const double value = energies[a] = lightEnergy(sorted[a]);
        m_lightChanges[a] = value;
        ++a;
        changed += value;
        totalNew += value;
      } else {
        const double value = m_temporalEnergies[b++];
        changed += value;
        totalOld += value;
      }
    }
    m_lightEnergies.swap(energies);
    m_inputEnergy = totalNew;
    m_significanceValid = true;
    if (sorted.empty() != before.empty() || changed > .25 * std::max(totalOld, totalNew)) {
      ++lightingGeneration;
      ++g_lightChurn.snapshots;
      m_temporalLights = sorted;
      m_temporalEnergies = m_lightEnergies;
      std::fill(m_lightChanges.begin(), m_lightChanges.end(), 0.);
      std::iota(m_snapshotOf.begin(), m_snapshotOf.end(), 0u);
      m_changedEnergy = 0;
      m_snapshotEnergy = totalNew;
    } else {
      m_changedEnergy = changed;
      m_snapshotEnergy = totalOld;
    }
  }

  // Nodes are laid out with both children of a node adjacent: the descent in
  // light_bvh.glsl reads both at every level, so one memory neighborhood per
  // level instead of a far jump to every right subtree. With a dynamic part
  // the root's children are the two parts (nodes 1 and 2), the static part's
  // nodes follow, and the dynamic part's come last; leaf ranks and emitters
  // are in the same order (static, then dynamic).
  void LightBvh::build(std::vector<SphereLight> statics, std::vector<uint64_t> staticStamps,
                       std::vector<uint64_t> staticSeen, std::vector<SphereLight> dynamics,
                       std::vector<uint64_t> dynamicStamps, std::vector<uint64_t> dynamicSeen, Reason reason) {
    // A light's identity across builds (leafRemap).
    const auto lightKey = [](const SphereLight &light) { return light.id * 4 + light.triangle; };
    std::vector<uint64_t> oldLeaves(m_nodes.size(), 0);
    for (size_t i = 0; i < m_nodes.size(); ++i)
      if (m_nodes[i].links[3] == 1 && m_nodes[i].links[2] < m_lights.size())
        oldLeaves[i] = lightKey(m_lights[m_nodes[i].links[2]]);
    // (With builds put off, a dynamic part from the start: gaining one is a build.)
    m_split |= !dynamics.empty() || (m_deferBuilds && !statics.empty());
    m_staticReal = uint32_t(statics.size());
    m_dynamicReal = uint32_t(dynamics.size());
    m_lights = std::move(statics);
    m_stamps = std::move(staticStamps);
    if (m_split && m_lights.empty()) {
      m_lights.emplace_back();
      m_stamps.push_back(0);
    }
    m_staticCount = uint32_t(m_lights.size());
    m_present.assign(m_staticCount, 1);
    m_seen = std::move(staticSeen);
    m_seen.resize(m_staticCount, m_update);
    for (uint32_t slot = 0; slot < m_staticReal; ++slot)
      m_present[slot] = m_seen[slot] == m_update;
    m_lights.insert(m_lights.end(), dynamics.begin(), dynamics.end());
    m_stamps.insert(m_stamps.end(), dynamicStamps.begin(), dynamicStamps.end());
    m_dynamicSeen = std::move(dynamicSeen);
    if (m_split && dynamics.empty()) {
      m_lights.emplace_back();
      m_stamps.push_back(0);
    }
    const uint32_t total = uint32_t(m_lights.size());
    m_emitters.resize(total);
    for (uint32_t i = 0; i < total; ++i)
      m_emitters[i] = emitterOf(m_lights[i]);
    m_clusters.clear();
    m_centers.clear();
    m_coneAngles.clear();
    makeClusters(0, m_staticCount);
    m_staticClusters = uint32_t(m_clusters.size());
    makeClusters(m_staticCount, total);
    const uint32_t leaves = uint32_t(m_clusters.size());
    m_nodes.clear();
    m_parents.clear();
    m_leaves.assign(total, 0);
    m_nodes.reserve(2 * size_t(leaves) - 1);
    depth = 0;
    m_splitDepthLimit = 2 * uint32_t(std::ceil(std::log2(std::max(leaves, 1u)))) + 2;
    std::vector<uint32_t> order(leaves);
    std::iota(order.begin(), order.end(), 0u);
    m_units.clear();
    if (!m_split) {
      m_nodes.emplace_back();
      m_parents.push_back(0);
      buildInto(0, order, 0, leaves, 1);
      m_staticNodes = uint32_t(m_nodes.size());
      m_staticDepth = depth;
    } else {
      m_nodes.resize(3);
      m_parents.assign(3, 0);
      buildInto(1, order, 0, m_staticClusters, 2);
      m_staticNodes = uint32_t(m_nodes.size());
      m_staticDepth = depth;
      m_units.clear();
      buildDynamicPart({}, false);
      m_nodes[0].links[0] = 1;
      m_nodes[0].links[1] = 2;
      m_nodes[0].links[2] = 0;
      m_nodes[0].links[3] = leaves;
      bounds(0);
    }
    m_builtAt = m_update;
    m_builtAtPosition.clear();
    for (uint32_t slot = 0; slot < m_staticReal && !m_lights[slot].triangle; ++slot)
      m_builtAtPosition.push_back({m_lights[slot].position[0], m_lights[slot].position[1], m_lights[slot].position[2]});
    m_structure = m_changing;
    m_leafRemap.clear();
    if (!oldLeaves.empty()) {
      std::unordered_map<uint64_t, uint32_t> leafOf;
      leafOf.reserve(m_lights.size());
      for (uint32_t i = 0; i < m_nodes.size(); ++i)
        if (m_nodes[i].links[3] == 1)
          for (uint32_t e = m_nodes[i].links[2], end = e + std::max(m_nodes[i].links[1], 1u);
               e < end && e < m_lights.size(); ++e)
            if (m_lights[e].id)
              leafOf.emplace(lightKey(m_lights[e]), i);
      m_leafRemap.assign(oldLeaves.size(), 0);
      for (size_t i = 0; i < oldLeaves.size(); ++i)
        if (oldLeaves[i]) {
          const auto found = leafOf.find(oldLeaves[i]);
          if (found != leafOf.end())
            m_leafRemap[i] = found->second + 1;
        }
    }
    ++builds;
    ++buildReasons[lastBuildReason = reason];
  }

  // The dynamic part again, from m_lights behind the static emitters. Static
  // nodes, emitters and leaf ranks stay as they are.
  void LightBvh::buildDynamic(bool structure, std::span<const uint32_t> origin, bool carry) {
    if (structure)
      m_structure = m_changing;
    if (m_lights.size() == m_staticCount) {
      m_lights.emplace_back();
      m_stamps.push_back(0);
      origin = {};
    }
    depth = m_staticDepth;
    buildDynamicPart(origin, carry);
    m_nodes[0].links[3] = uint32_t(m_clusters.size());
    m_dirty.resize(m_nodes.size());
    std::fill(m_dirty.begin() + m_staticNodes, m_dirty.end(), 0);
    m_dirty[0] = 1;
  }

  struct LightBvh::DynamicBuild {
    struct Item {
      uint32_t firstCluster = 0, clusters = 0;
      uint32_t reuse = ~0u; // the unit of `old` whose subtree it keeps
      Extent extent;
    };
    std::vector<Item> items; // per unit
    std::vector<std::array<float, 3>> centers;
    std::vector<float> coneAngles;
    std::vector<uint32_t> order, leafOrder; // units; leaves by rank
    std::vector<Unit> old, units;
    // The nodes as they were: the dynamic part's root, and those from oldBase.
    LightNode oldRoot;
    std::vector<LightNode> oldNodes;
    uint32_t oldBase = 0;
    bool carry = false;
  };

  void LightBvh::buildDynamicPart(std::span<const uint32_t> origin, bool carry) {
    const uint32_t total = uint32_t(m_lights.size()), count = total - m_staticCount;
    DynamicBuild build;
    build.carry = carry;
    build.oldBase = m_staticNodes;
    build.old = std::move(m_units);
    m_units.clear();
    if (origin.size() != count)
      build.old.clear();
    for (uint32_t i = m_staticCount; i < total;) {
      uint32_t j = i + 1;
      const auto &first = m_lights[i];
      if (first.group)
        while (j < total && m_lights[j].group == first.group && m_lights[j].triangle == first.triangle)
          ++j;
      Unit unit;
      unit.triangle = first.triangle;
      unit.group = first.group;
      unit.firstEmitter = i;
      unit.emitters = j - i;
      build.units.push_back(unit);
      i = j;
    }
    const uint32_t units = uint32_t(build.units.size());
    build.items.resize(units);
    // Units whose lights are those of a unit before, in the same slots of it.
    bool reused = false;
    uint32_t firstShifted = ~0u; // the first emitter (as before) of those that move
    for (uint32_t u = 0, o = 0; u < units && !build.old.empty(); ++u) {
      const auto &unit = build.units[u];
      if (!unit.group)
        continue;
      const auto key = std::tie(unit.triangle, unit.group);
      while (o < build.old.size() && std::tie(build.old[o].triangle, build.old[o].group) < key)
        ++o;
      if (o == build.old.size() || std::tie(build.old[o].triangle, build.old[o].group) != key ||
          build.old[o].emitters != unit.emitters)
        continue;
      const uint32_t slot = unit.firstEmitter - m_staticCount, before = build.old[o].firstEmitter - m_staticCount;
      if (origin[slot] != before || origin[slot + unit.emitters - 1] != before + unit.emitters - 1)
        continue;
      build.items[u].reuse = o;
      reused = true;
      if (unit.firstEmitter != build.old[o].firstEmitter)
        firstShifted = std::min(firstShifted, build.old[o].firstEmitter);
    }
    if (reused) {
      build.oldRoot = m_nodes[2];
      build.oldNodes.assign(m_nodes.begin() + m_staticNodes, m_nodes.end());
    }
    // Emitters: kept units' as they were (with their shares of their leaves),
    // moved to their new places.
    if (carry && firstShifted != ~0u)
      m_emitterScratch.assign(m_emitters.begin() + firstShifted, m_emitters.end());
    m_emitters.resize(total);
    for (uint32_t u = 0; u < units; ++u) {
      const auto &unit = build.units[u];
      if (carry && build.items[u].reuse != ~0u) {
        const uint32_t before = build.old[build.items[u].reuse].firstEmitter;
        if (before != unit.firstEmitter)
          std::copy_n(m_emitterScratch.begin() + (before - firstShifted), unit.emitters,
                      m_emitters.begin() + unit.firstEmitter);
        continue;
      }
      for (uint32_t e = unit.firstEmitter; e < unit.firstEmitter + unit.emitters; ++e)
        m_emitters[e] = emitterOf(m_lights[e]);
    }
    m_clusters.resize(m_staticClusters);
    m_centers.resize(m_staticClusters);
    m_coneAngles.resize(m_staticClusters);
    const auto clusterStart = std::chrono::steady_clock::now();
    makeClusters(m_staticCount, total);
    const uint32_t leaves = uint32_t(m_clusters.size()), dynamicLeaves = leaves - m_staticClusters;
    m_clusterMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clusterStart).count();
    // Each unit's leaves, and what a split weighs it by.
    build.centers.resize(units);
    build.coneAngles.resize(units);
    for (uint32_t u = 0, c = m_staticClusters; u < units; ++u) {
      const auto &unit = build.units[u];
      auto &item = build.items[u];
      item.firstCluster = c;
      while (c < leaves && m_clusters[c].first < unit.firstEmitter + unit.emitters)
        ++c;
      item.clusters = c - item.firstCluster;
      std::array<double, 3> center{};
      for (uint32_t e = unit.firstEmitter; e < unit.firstEmitter + unit.emitters; ++e) {
        const auto &light = m_lights[e];
        for (unsigned k = 0; k < 3; ++k) {
          item.extent.minimum[k] = std::min(item.extent.minimum[k], light.position[k]);
          item.extent.maximum[k] = std::max(item.extent.maximum[k], light.position[k]);
          center[k] += light.position[k];
        }
        // (A triangle's static cone is every direction: one union is all.)
        if (!light.triangle || e == unit.firstEmitter)
          item.extent.cone = unionCone(item.extent.cone, staticCone(light));
      }
      for (unsigned k = 0; k < 3; ++k)
        build.centers[u][k] = float(center[k] / unit.emitters);
      item.extent.count = item.clusters;
      const auto &cone = item.extent.cone;
      build.coneAngles[u] = float(cone.valid ? std::min(cone.thetaO + cone.thetaE, kPi) : kPi);
    }
    m_nodes.resize(m_staticNodes + (dynamicLeaves > 1 ? 2 * size_t(dynamicLeaves) - 2 : 0));
    m_parents.resize(m_nodes.size());
    m_leaves.resize(total);
    if (m_nodeChanged.size() < m_nodes.size())
      m_nodeChanged.resize(m_nodes.size());
    if (m_emitterChanged.size() < m_emitters.size())
      m_emitterChanged.resize(m_emitters.size());
    m_nodes[2] = {};
    m_splitDepthLimit = 2 * uint32_t(std::ceil(std::log2(std::max(leaves, 1u)))) + 2;
    build.order.resize(units);
    std::iota(build.order.begin(), build.order.end(), 0u);
    build.leafOrder.resize(leaves);
    depth = std::max(depth, buildUnits(2, build, 0, units, 2, m_staticNodes, m_staticClusters));
    m_units = std::move(build.units);
    m_dynamicMoved = false;
    m_groupedAt = m_update;
  }

  void LightBvh::regroup() {
    if (!m_dynamicMoved || !m_split || m_units.size() < 3 ||
        m_update - m_groupedAt < std::max<uint64_t>(kRegroup, m_dynamicReal / kRegroupShare))
      return;
    // Every unit keeps its subtree; the nodes above them are made again.
    std::vector<uint32_t> origin(m_dynamicReal);
    std::iota(origin.begin(), origin.end(), 0u);
    m_dirty.assign(m_nodes.size(), 0);
    buildDynamic(false, origin, true);
    bounds(0);
    ++dynamicBuilds;
  }

  // A subtree over the units order[begin, end) at `index`, its other nodes
  // from `next` and its leaves from rank `rank`, laid out as buildNodes lays
  // out one over as many leaves.
  uint32_t LightBvh::buildUnits(uint32_t index, DynamicBuild &build, uint32_t begin, uint32_t end, uint32_t level,
                                uint32_t next, uint32_t rank) {
    if (end - begin == 1) {
      const uint32_t id = build.order[begin];
      const auto &item = build.items[id];
      auto &unit = build.units[id];
      unit.root = index;
      unit.next = next;
      unit.rank = rank;
      if (item.reuse == ~0u) {
        std::iota(build.leafOrder.begin() + rank, build.leafOrder.begin() + rank + item.clusters, item.firstCluster);
        const uint32_t deepest = buildNodes(index, build.leafOrder, rank, rank + item.clusters, level, next);
        unit.depth = deepest - level;
        return deepest;
      }
      // The subtree it had, in its new place.
      const Unit &old = build.old[item.reuse];
      const uint32_t nodeShift = next - old.next, rankShift = rank - old.rank,
                     emitterShift = unit.firstEmitter - old.firstEmitter;
      const bool moved = nodeShift || rankShift || emitterShift || index != old.root;
      const uint32_t below = item.clusters > 1 ? 2 * item.clusters - 2 : 0;
      const auto place = [&](LightNode node, uint32_t at) {
        if (node.links[3] == 1) {
          node.links[0] += rankShift;
          node.links[2] += emitterShift;
          for (uint32_t e = node.links[2], last = e + std::max(node.links[1], 1u); e < last; ++e)
            m_leaves[e] = at;
        } else {
          node.links[0] += nodeShift;
          node.links[1] += nodeShift;
          node.links[2] += rankShift;
          m_parents[node.links[0]] = m_parents[node.links[1]] = at;
        }
        m_nodes[at] = node;
        if (moved)
          m_nodeChanged[at] = m_changing;
      };
      place(old.root == 2 ? build.oldRoot : build.oldNodes[old.root - build.oldBase], index);
      for (uint32_t i = 0; i < below; ++i)
        place(build.oldNodes[old.next - build.oldBase + i], next + i);
      if (!build.carry) {
        // Its lights may have changed: every bound again, children first.
        for (uint32_t i = below; i-- > 0;)
          bounds(next + i);
        bounds(index);
      } else if (emitterShift)
        std::fill_n(m_emitterChanged.begin() + unit.firstEmitter, unit.emitters, m_changing);
      unit.depth = old.depth;
      return level + old.depth;
    }
    const auto leavesOf = [&](uint32_t from, uint32_t to) {
      uint32_t leaves = 0;
      for (uint32_t i = from; i < to; ++i)
        leaves += build.items[build.order[i]].clusters;
      return leaves;
    };
    m_nodes[index].links[3] = leavesOf(begin, end);
    const uint32_t middle = splitRange(build.order, begin, end, level, build.centers, build.coneAngles,
                                       [&](uint32_t unit) { return build.items[unit].extent; });
    const uint32_t leftLeaves = leavesOf(begin, middle);
    const uint32_t left = next, right = left + 1;
    m_nodes[left] = {};
    m_nodes[right] = {};
    m_parents[left] = index;
    m_parents[right] = index;
    m_nodes[index].links[0] = left;
    m_nodes[index].links[1] = right;
    m_nodes[index].links[2] = rank;
    const uint32_t leftNext = next + 2, rightNext = leftNext + 2 * leftLeaves - 2;
    uint32_t deepest = buildUnits(left, build, begin, middle, level + 1, leftNext, rank);
    deepest = std::max(deepest, buildUnits(right, build, middle, end, level + 1, rightNext, rank + leftLeaves));
    bounds(index);
    return deepest;
  }

  void LightBvh::buildInto(uint32_t index, std::vector<uint32_t> &order, uint32_t begin, uint32_t end, uint32_t level) {
    // A subtree of k leaves has 2k - 2 nodes below its root, in the order a
    // depth-first build appends them: every node's place is known before it
    // is made, so the halves of a large range are built at the same time.
    const uint32_t next = uint32_t(m_nodes.size()), leaves = end - begin;
    m_nodes.resize(next + (leaves > 1 ? 2 * size_t(leaves) - 2 : 0));
    m_parents.resize(m_nodes.size());
    if (m_nodeChanged.size() < m_nodes.size())
      m_nodeChanged.resize(m_nodes.size());
    if (m_emitterChanged.size() < m_emitters.size())
      m_emitterChanged.resize(m_emitters.size());
    depth = std::max(depth, buildNodes(index, order, begin, end, level, next));
  }

  // Threads building halves of a tree, of every hierarchy.
  static std::atomic<int> g_buildThreads{0};

  // Where the items order[begin, end) (leaves, or the dynamic part's units)
  // divide: orders them and returns the first of the second half. centers
  // and coneAngles are per item, extentOf an item's Extent.
  template <class ExtentOf>
  uint32_t LightBvh::splitRange(std::vector<uint32_t> &order, uint32_t begin, uint32_t end, uint32_t level,
                                const std::vector<std::array<float, 3>> &centers,
                                const std::vector<float> &coneAngles, ExtentOf &&extentOf) const {
    float minimum[3], maximum[3];
    std::fill_n(minimum, 3, std::numeric_limits<float>::max());
    std::fill_n(maximum, 3, std::numeric_limits<float>::lowest());
    for (uint32_t i = begin; i < end; ++i)
      for (unsigned c = 0; c < 3; ++c) {
        minimum[c] = std::min(minimum[c], centers[order[i]][c]);
        maximum[c] = std::max(maximum[c], centers[order[i]][c]);
      }
    unsigned axis = 0;
    for (unsigned c = 1; c < 3; ++c)
      if (maximum[c] - minimum[c] > maximum[axis] - minimum[axis])
        axis = c;
    uint32_t middle = begin + (end - begin) / 2;
    const auto byAxis = [&](unsigned a) {
      return [&, a](uint32_t x, uint32_t y) {
        const float vx = a < 3 ? centers[x][a] : coneAngles[x];
        const float vy = a < 3 ? centers[y][a] : coneAngles[y];
        return vx != vy ? vx < vy : x < y;
      };
    };
    // The count median on the widest axis keeps the tree balanced, but it
    // can keep a small nearby light with huge distant emitters (a 3D
    // skybox's lit windows) for several levels, where the shared box's
    // distance regularization starves it; so do a few lights far below a
    // map, stretching a box 16000 units, or narrow spotlights grouped with
    // wide/emissive lights. Take a surface-area orientation heuristic (SAOH)
    // split instead when it is at least a fifth cheaper, above a depth bound
    // (uniform omni grids keep the median up to about .85). It reads only
    // the emitters' positions, counts and static spotlight cones, which
    // refits keep: a refit must match a rebuild.
    if (level < m_splitDepthLimit) {
      std::vector<Extent> extents(end - begin), suffix(end - begin + 1);
      uint32_t directionalCount = 0;
      Cone directionalCone;
      for (uint32_t i = begin; i < end; ++i) {
        auto &extent = extents[i - begin];
        extent = extentOf(order[i]);
        if (coneAngles[order[i]] < float(kPi - 1e-4)) {
          ++directionalCount;
          directionalCone = unionCone(directionalCone, extent.cone);
        }
      }
      // Within a fixture-scale cluster mixing directional spotlights and
      // omnidirectional emitters, isolate the directional lights before they
      // pair with an omni leaf and leak out-of-cone power onto it.
      const bool isolateDirectional = end - begin <= 8 && directionalCount > 0 && directionalCount < end - begin &&
                                      directionalCone.valid && directionalCone.thetaO + directionalCone.thetaE < kPi - 1e-4;
      if (isolateDirectional) {
        axis = 3;
        middle = begin + directionalCount;
      } else {
        const auto cost = [&](const Extent &e) { return e.count * (e.size() + 1.) * orientationMeasure(e.cone); };
        double medianCost = 0, bestCost = std::numeric_limits<double>::max(),
               bestBalancedCost = std::numeric_limits<double>::max();
        unsigned bestAxis = axis, bestBalancedAxis = axis;
        uint32_t bestSplit = middle, bestBalancedSplit = middle;
        const uint32_t n = end - begin;
        std::vector<uint32_t> sorted(order.begin() + begin, order.begin() + end), local(n);
        for (unsigned a = 0; a < 4; ++a) {
          std::iota(local.begin(), local.end(), 0u);
          std::sort(local.begin(), local.end(),
                    [&](uint32_t x, uint32_t y) { return byAxis(a)(sorted[x], sorted[y]); });
          suffix[n] = {};
          for (uint32_t i = n; i-- > 0;) {
            suffix[i] = suffix[i + 1];
            suffix[i].add(extents[local[i]]);
          }
          Extent prefix;
          for (uint32_t i = 1; i < n; ++i) {
            prefix.add(extents[local[i - 1]]);
            const double c = cost(prefix) + cost(suffix[i]);
            if (a == axis && begin + i == middle)
              medianCost = c;
            if (c < bestCost) {
              bestCost = c;
              bestAxis = a;
              bestSplit = begin + i;
            }
            const double gap = a < 3 ? double(suffix[i].minimum[a]) - prefix.maximum[a] : 0.;
            const double widestSpan = double(maximum[axis]) - minimum[axis];
            const bool cleanGap = (n >= 32 && gap > .18 * widestSpan) || (n >= 10 && gap > .35 * widestSpan);
            if (cleanGap && 4 * std::min(i, n - i) >= n && c < bestBalancedCost) {
              bestBalancedCost = c;
              bestBalancedAxis = a;
              bestBalancedSplit = begin + i;
            }
          }
        }
        if (bestCost < .8 * medianCost) {
          axis = bestAxis;
          middle = bestSplit;
        } else if (bestBalancedCost < .95 * medianCost) {
          axis = bestBalancedAxis;
          middle = bestBalancedSplit;
        }
      }
    }
    if (middle == begin + (end - begin) / 2 && axis < 3)
      std::nth_element(order.begin() + begin, order.begin() + middle, order.begin() + end, byAxis(axis));
    else
      std::sort(order.begin() + begin, order.begin() + end, byAxis(axis));
    return middle;
  }

  uint32_t LightBvh::buildNodes(uint32_t index, std::vector<uint32_t> &order, uint32_t begin, uint32_t end,
                                uint32_t level, uint32_t next) {
    uint32_t deepest = level;
    m_nodes[index].links[3] = end - begin;
    // Subtrees are not contiguous in node order (siblings are adjacent), so
    // each node records the first position of its leaves in leaf order
    // (links[0] of a leaf, links[2] of an internal node): subtree membership
    // is a leaf-rank range test (light_guiding.glsl lightRank).
    if (end - begin == 1) {
      const auto [first, count] = m_clusters[order[begin]];
      m_nodes[index].links[0] = begin;
      m_nodes[index].links[1] = count;
      m_nodes[index].links[2] = first;
      for (uint32_t e = first; e < first + count; ++e)
        m_leaves[e] = index;
    } else {
      const uint32_t middle = splitRange(order, begin, end, level, m_centers, m_coneAngles, [&](uint32_t leaf) {
        Extent extent;
        const auto [first, count] = m_clusters[leaf];
        for (uint32_t e = first; e < first + count; ++e) {
          const auto &light = m_lights[e];
          for (unsigned c = 0; c < 3; ++c) {
            extent.minimum[c] = std::min(extent.minimum[c], light.position[c]);
            extent.maximum[c] = std::max(extent.maximum[c], light.position[c]);
          }
          extent.cone = unionCone(extent.cone, staticCone(light));
        }
        // Count leaves, not raw triangles in a cluster, so a 16-triangle
        // emissive leaf does not outweigh a spotlight or sphere light 16:1.
        extent.count = 1.;
        return extent;
      });
      const uint32_t left = next, right = left + 1;
      m_nodes[left] = {};
      m_nodes[right] = {};
      m_parents[left] = index;
      m_parents[right] = index;
      m_nodes[index].links[0] = left;
      m_nodes[index].links[1] = right;
      m_nodes[index].links[2] = begin;
      // The left half's nodes, then the right half's.
      const uint32_t leftNext = next + 2, rightNext = leftNext + 2 * (middle - begin) - 2;
      // The smaller half on another thread while few are busy (splits by
      // cost are often lopsided, so a count of forks along the way would stop
      // at the first few).
      constexpr int kThreads = 7;
      const bool fork = std::min(middle - begin, end - middle) >= m_forkLeaves &&
                        g_buildThreads.fetch_add(1, std::memory_order_relaxed) < kThreads;
      if (!fork && std::min(middle - begin, end - middle) >= m_forkLeaves)
        g_buildThreads.fetch_sub(1, std::memory_order_relaxed);
      if (fork) {
        // (Each writes its own nodes, leaves, emitters and range of the order.)
        const bool leftSmaller = middle - begin < end - middle;
        auto other = std::async(std::launch::async, [&, this] {
          const uint32_t d = leftSmaller ? buildNodes(left, order, begin, middle, level + 1, leftNext)
                                         : buildNodes(right, order, middle, end, level + 1, rightNext);
          g_buildThreads.fetch_sub(1, std::memory_order_relaxed);
          return d;
        });
        deepest = leftSmaller ? buildNodes(right, order, middle, end, level + 1, rightNext)
                              : buildNodes(left, order, begin, middle, level + 1, leftNext);
        deepest = std::max(deepest, other.get());
      } else {
        deepest = buildNodes(left, order, begin, middle, level + 1, leftNext);
        deepest = std::max(deepest, buildNodes(right, order, middle, end, level + 1, rightNext));
      }
    }
    bounds(index);
    return deepest;
  }

  bool LightBvh::changedSince(uint64_t instance, uint64_t since, Ranges &emitters, Ranges &nodes) const {
    emitters.clear();
    nodes.clear();
    if (instance != m_instance || since < m_structure || since > generation ||
        m_emitterChanged.size() < m_emitters.size() || m_nodeChanged.size() < m_nodes.size())
      return false;
    // Ranges of entries changed after `since`, joined across gaps of up to
    // kJoin unchanged ones (fewer, larger copies).
    constexpr uint32_t kJoin = 8;
    const auto collect = [&](const std::vector<uint64_t> &changed, uint32_t count, Ranges &out) {
      for (uint32_t i = 0; i < count; ++i)
        if (changed[i] > since) {
          if (!out.empty() && i - out.back().second <= kJoin)
            out.back().second = i + 1;
          else
            out.emplace_back(i, i + 1);
        }
    };
    collect(m_emitterChanged, uint32_t(m_emitters.size()), emitters);
    collect(m_nodeChanged, uint32_t(m_nodes.size()), nodes);
    return true;
  }

  void LightBvh::bounds(uint32_t index) {
    auto &node = m_nodes[index];
    if (m_nodeChanged.size() < m_nodes.size())
      m_nodeChanged.resize(m_nodes.size());
    m_nodeChanged[index] = m_changing;
    if (node.links[3] == 1) {
      if (m_emitterChanged.size() < m_emitters.size())
        m_emitterChanged.resize(m_emitters.size());
      std::fill_n(m_emitterChanged.begin() + node.links[2], std::max(node.links[1], 1u), m_changing);
      // A leaf's emitters: bounds of the lit ones (all when none is, as for
      // internal nodes below), summed power, and each one's share of it.
      const uint32_t first = node.links[2], count = std::max(node.links[1], 1u);
      const double exponent = m_powerExponent;
      const auto power = [exponent](const SphereLight &light) {
        const double p = lightPower(light);
        return exponent == 1 ? p : std::pow(p, exponent);
      };
      double total = 0;
      for (uint32_t e = first; e < first + count; ++e)
        total += power(m_lights[e]);
      std::fill_n(node.minimumPower, 3, std::numeric_limits<float>::max());
      std::fill_n(node.maximum, 4, std::numeric_limits<float>::lowest());
      double running = 0;
      Cone leafCone;
      for (uint32_t e = first; e < first + count; ++e) {
        const auto &light = m_lights[e];
        const double own = power(light);
        if (own > 0 || total == 0) {
          if (light.triangle) {
            for (unsigned v = 0; v < 3; ++v)
              for (unsigned c = 0; c < 3; ++c) {
                node.minimumPower[c] = std::min(node.minimumPower[c], light.corners[v][c]);
                node.maximum[c] = std::max(node.maximum[c], light.corners[v][c]);
              }
          } else {
            for (unsigned c = 0; c < 3; ++c) {
              node.minimumPower[c] = std::min(node.minimumPower[c], light.position[c] - light.radius);
              node.maximum[c] = std::max(node.maximum[c], light.position[c] + light.radius);
            }
          }
          leafCone = unionCone(leafCone, emitterCone(light));
        }
        node.maximum[3] = std::max(node.maximum[3], light.radius * light.radius);
        const double share = total > 0 ? own / total : 1. / count;
        running += share;
        m_emitters[e].shaping[2] = e + 1 == first + count ? 1.f : float(running);
        m_emitters[e].shaping[3] = float(share);
      }
      node.minimumPower[3] = float(total);
      storeNodeCone(node, total > 0 ? leafCone : omniCone());
    } else {
      const auto &a = m_nodes[node.links[0]], &b = m_nodes[node.links[1]];
      if (a.minimumPower[3] == 0 || b.minimumPower[3] == 0) {
        // Keep zero-power slots for cheap refits without expanding the live
        // influence bounds around distant unlit redstone torches.
        const auto &live = a.minimumPower[3] > 0 ? a : b;
        std::copy_n(live.minimumPower, 3, node.minimumPower);
        std::copy_n(live.maximum, 4, node.maximum);
        std::copy_n(live.coneAxis, 3, node.coneAxis);
        node.coneAngles = live.coneAngles;
      } else {
        for (unsigned c = 0; c < 3; ++c) {
          node.minimumPower[c] = std::min(a.minimumPower[c], b.minimumPower[c]);
          node.maximum[c] = std::max(a.maximum[c], b.maximum[c]);
        }
        node.maximum[3] = std::max(a.maximum[3], b.maximum[3]);
        storeNodeCone(node, unionCone(unpackNodeCone(a), unpackNodeCone(b)));
      }
      node.minimumPower[3] = a.minimumPower[3] + b.minimumPower[3];
    }
  }

  double LightBvh::falloff(double distanceSquared, double range) {
    if (range <= 0)
      return 1;
    const auto t = std::clamp((distanceSquared / (range * range) - .5625) * (16. / 7.), 0., 1.);
    return (1 - t) * (1 - t) * (1 + 2 * t);
  }

  bool LightBvh::save(const char *path) const {
    FILE *out = std::fopen(path, "wb");
    if (!out)
      return false;
    const uint32_t counts[2] = {uint32_t(m_nodes.size()), uint32_t(m_emitters.size())};
    const bool written =
        std::fwrite(counts, sizeof(counts), 1, out) == 1 &&
        std::fwrite(m_nodes.data(), sizeof(LightNode), m_nodes.size(), out) == m_nodes.size() &&
        std::fwrite(m_emitters.data(), sizeof(LightEmitter), m_emitters.size(), out) == m_emitters.size();
    return std::fclose(out) == 0 && written;
  }

  double LightBvh::weight(const LightNode &node, const float position[3], const float normal[3], double range) {
    double distance2 = 0, radius2 = 0, toward = 0, reach = 0, nearest2 = 0, alongCone = 0;
    for (unsigned c = 0; c < 3; ++c) {
      const double half = .5 * (node.maximum[c] - node.minimumPower[c]);
      const double delta = .5 * (node.maximum[c] + node.minimumPower[c]) - position[c];
      distance2 += delta * delta;
      radius2 += half * half;
      toward += delta * normal[c];
      reach += half * std::abs(normal[c]);
      alongCone -= delta * node.coneAxis[c];
      const double nearest = std::max(std::abs(delta) - half, 0.);
      nearest2 += nearest * nearest;
    }
    // Cull only when the entire box is below the receiving plane
    // (light_bvh.glsl).
    if (toward + reach <= 0)
      return 0;
    double coneWeight = 1.;
    if (node.coneAngles != kOmniConeAngles && distance2 > radius2) {
      const auto [cosO, cosE] = unpackConeCos(node.coneAngles);
      const double invD = 1. / std::sqrt(distance2);
      const double cosT = std::clamp(alongCone * invD, -1., 1.);
      const double sinT = std::sqrt(std::max(0., 1. - cosT * cosT));
      const double sinO = std::sqrt(std::max(0., 1. - cosO * cosO));
      const bool withinO = cosT >= cosO;
      const double cos1 = withinO ? 1. : cosT * cosO + sinT * sinO;
      const double sin1 = withinO ? 0. : std::max(0., sinT * cosO - cosT * sinO);
      const double sinU = std::sqrt(radius2) * invD;
      const double cosU = std::sqrt(std::max(0., distance2 - radius2)) * invD;
      const double cosPrime = cos1 >= cosU ? 1. : cos1 * cosU + sin1 * sinU;
      if (cosPrime <= cosE - 1e-4)
        return 0;
      coneWeight = std::clamp((cosPrime - cosE) / std::max(1. - cosE, 1e-4), 1e-3, 1.);
    }
    // Nearest-box times center distance (light_bvh.glsl).
    const double regularized = std::max(std::sqrt(nearest2 * distance2), .01 * radius2);
    const double cosine = std::min(1., (toward + reach) / std::sqrt(std::max(regularized, 1.e-12)));
    return falloff(nearest2, range) * node.minimumPower[3] * cosine * coneWeight /
           std::max({regularized, double(node.maximum[3]), 1.e-12});
  }

  void LightTreeBuilds::start(LightBvh &tree, size_t lights, uint64_t serial) {
    if (!m_work)
      m_work = std::make_unique<Work>();
    auto &work = *m_work;
    // The whole tree but the parts a build makes anew and scratch space, which
    // are most of it. (Taken out for the copy, so that a new member is copied
    // unless it is named here.)
    {
      auto left =
          std::make_tuple(std::move(tree.m_emitters), std::move(tree.m_emitterScratch), std::move(tree.m_input),
                          std::move(tree.m_sorted), std::move(tree.m_sortKeys), std::move(tree.m_sortSpare),
                          std::move(tree.m_emitterChanged), std::move(tree.m_nodeChanged), std::move(tree.m_units),
                          std::move(tree.m_clusters), std::move(tree.m_centers), std::move(tree.m_coneAngles),
                          std::move(tree.m_lightEnergies), std::move(tree.m_lightChanges),
                          std::move(tree.m_energyScratch), std::move(tree.m_snapshotOf), std::move(tree.m_leafRemap));
      work.tree = tree;
      std::tie(tree.m_emitters, tree.m_emitterScratch, tree.m_input, tree.m_sorted, tree.m_sortKeys, tree.m_sortSpare,
               tree.m_emitterChanged, tree.m_nodeChanged, tree.m_units, tree.m_clusters, tree.m_centers,
               tree.m_coneAngles, tree.m_lightEnergies, tree.m_lightChanges, tree.m_energyScratch, tree.m_snapshotOf,
               tree.m_leafRemap) = std::move(left);
    }
    work.serial = serial;
    work.builds = tree.builds;
    work.dynamicBuilds = tree.dynamicBuilds;
    work.lights = lights;
    work.ranges.clear();
    work.dropped = false;
    ++started;
    work.running = std::async(std::launch::async, [&work] {
      auto &t = work.tree;
      // The input that made the tree, from its slots: each light is in one.
      t.m_sorted.resize(t.m_order.size());
      work.input.resize(t.m_order.size());
      for (size_t p = 0; p < t.m_order.size(); ++p)
        work.input[t.m_order[p]] = t.m_sorted[p] = t.m_lights[t.m_slotOf[p]];
      t.m_emitters.resize(t.m_lights.size());
      t.m_deferBuilds = false;
      t.m_forceBuild = true;
      LightBvh::InputChanges whole;
      whole.serial = work.serial;
      t.update(work.input, &whole);
      t.m_forceBuild = false;
    });
  }

  void LightTreeBuilds::update(LightBvh &tree, std::span<const SphereLight> lights,
                               const LightBvh::InputChanges &changes) {
    auto *work = m_work && m_work->running.valid() ? m_work.get() : nullptr;
    if (work) {
      // What changed since it was started.
      if (!changes.previous)
        work->dropped = true;
      for (const auto &[first, end] : changes.ranges)
        if (first < work->lights)
          work->ranges.emplace_back(first, uint32_t(std::min<size_t>(end, work->lights)));
      work->dropped |= tree.builds != work->builds || tree.clusterSize() != work->tree.clusterSize() ||
                       tree.m_powerExponent != work->tree.m_powerExponent || lights.size() < work->lights;
      if (work->running.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        bool ready = !work->dropped;
        try {
          work->running.get();
        } catch (...) {
          ready = false; // out of memory: the tree goes on as it is
        }
        if (ready) {
          auto &built = work->tree;
          auto &ranges = work->ranges;
          std::sort(ranges.begin(), ranges.end());
          size_t kept = 0;
          for (size_t i = 0; i < ranges.size(); ++i)
            if (kept && ranges[i].first <= ranges[kept - 1].second)
              ranges[kept - 1].second = std::max(ranges[kept - 1].second, ranges[i].second);
            else
              ranges[kept++] = ranges[i];
          ranges.resize(kept);
          LightBvh::InputChanges since;
          since.serial = changes.serial;
          since.previous = work->serial;
          since.ranges.swap(ranges);
          since.appended = uint32_t(lights.size() - work->lights);
          built.m_update = tree.m_update;
          built.deferBuilds(true);
          const uint64_t dynamicBuilds = built.dynamicBuilds;
          built.update(lights, &since);
          ranges.swap(since.ranges);
          // The same tree one generation on: copied whole, its static part new.
          built.generation = built.m_structure = std::max(built.generation, tree.generation) + 1;
          built.lightingGeneration = std::max(built.lightingGeneration, tree.lightingGeneration);
          built.visibilityGeneration = std::max(built.visibilityGeneration, tree.visibilityGeneration) + 1;
          built.refits = std::max(built.refits, tree.refits);
          built.changedOnly = std::max(built.changedOnly, tree.changedOnly);
          built.appendedOnly = std::max(built.appendedOnly, tree.appendedOnly);
          built.sorts = std::max(built.sorts, tree.sorts);
          // The remap is by the nodes of the tree that was copied: its dynamic
          // part's are others where that was built again since, as are the
          // leaves it leads to where the changes above did.
          built.m_leafRemap.resize(tree.m_nodes.size());
          if (tree.dynamicBuilds != work->dynamicBuilds)
            std::fill(built.m_leafRemap.begin() + std::min<size_t>(tree.m_staticNodes, built.m_leafRemap.size()),
                      built.m_leafRemap.end(), 0u);
          if (built.dynamicBuilds != dynamicBuilds)
            for (auto &leaf : built.m_leafRemap)
              if (leaf > built.m_staticNodes)
                leaf = 0;
          built.dynamicBuilds = std::max(built.dynamicBuilds, tree.dynamicBuilds);
          std::swap(tree, built);
          ++taken;
          return;
        }
        ++dropped;
        work = nullptr;
      }
    }
    const bool large = lights.size() > LightBvh::kSmallBuild;
    tree.deferBuilds(large || work);
    // (A tree that has not taken this input's predecessor compares everything.)
    tree.update(lights, &changes);
    if (large && !work && tree.buildDue() && tree.m_inputSerial == changes.serial && !tree.m_slotOf.empty() &&
        tree.m_order.size() == lights.size() &&
        std::find(tree.m_slotOf.begin(), tree.m_slotOf.end(), ~0u) == tree.m_slotOf.end())
      start(tree, lights.size(), changes.serial);
  }
} // namespace remix::scene
