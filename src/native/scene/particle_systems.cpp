#include "scene/particle_systems.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace remix::scene {
  namespace {
    constexpr float pi = 3.14159265358979f;
    constexpr uint32_t keys = ParticleSystem::keys;
    bool finite(const float *values, size_t count) {
      return std::all_of(values, values + count, [](float v) { return std::isfinite(v); });
    }
    // Component `c` of a curve of evenly spaced keys, at t of a life.
    template <class Curve> float at(const Curve &curve, uint32_t c, float t, float otherwise) {
      if (!curve.pData || !curve.numberElements)
        return otherwise;
      constexpr size_t width = sizeof(*curve.pData) / sizeof(float);
      const auto *values = reinterpret_cast<const float *>(curve.pData);
      const float place = t * float(curve.numberElements - 1);
      const uint32_t first = std::min(uint32_t(place), curve.numberElements - 1),
                     next = std::min(first + 1, curve.numberElements - 1);
      const float a = values[first * width + c], b = values[next * width + c];
      return a + (b - a) * (place - float(first));
    }
    uint32_t packColor(const remixapi_AnimatedFloat4D &curve, float t) {
      uint32_t out = 0;
      for (uint32_t c = 0; c < 4; ++c)
        out |= uint32_t(std::clamp(at(curve, c, t, 1.f), 0.f, 1.f) * 255 + .5f) << (8 * c);
      return out;
    }
    uint64_t hashOf(const ParticleSystem &system, const Material *material) {
      uint64_t hash = 14695981039346656037ull ^ uint64_t(uintptr_t(material));
      const auto *bytes = reinterpret_cast<const uint8_t *>(&system);
      for (size_t i = 0; i < sizeof(system); i += 4) {
        uint32_t word;
        std::memcpy(&word, bytes + i, 4);
        hash = (hash ^ word) * 1099511628211ull;
        hash ^= hash >> 32;
      }
      return hash ? hash : 1;
    }
  } // namespace

  bool resolveParticleSystem(const remixapi_InstanceInfoParticleSystemEXT &info, const Material *material,
                             bool additive, float units, uint32_t upAxis, ParticleSystem &out, float &scale) {
    out = {};
    scale = 0;
    if (!info.maxNumParticles || !(info.spawnRatePerSecond > 0) || !(info.maxTimeToLive > 0))
      return false;
    for (uint32_t k = 0; k < keys; ++k) {
      const float t = float(k) / float(keys - 1);
      for (uint32_t c = 0; c < 2; ++c) {
        out.size[k][c] = std::max(at(info.minSize, c, t, 1.f), 0.f);
        out.size[k][2 + c] = std::max(at(info.maxSize, c, t, 1.f), 0.f);
      }
      for (float v : out.size[k])
        scale = std::max(scale, v);
      out.look[k][0] = packColor(info.minColor, t);
      out.look[k][1] = packColor(info.maxColor, t);
      out.look[k][2] = std::bit_cast<uint32_t>(at(info.minRotationSpeed, 0, t, 0.f));
      out.look[k][3] = std::bit_cast<uint32_t>(at(info.maxRotationSpeed, 0, t, 0.f));
    }
    if (!(scale > 0) || !std::isfinite(scale))
      return false;
    // Shares of the largest size, rounded: emitters that differ in scale alone
    // are one system.
    for (auto &row : out.size)
      for (float &v : row)
        v = std::round(v / scale * 1024) / 1024;
    scale *= units;
    out.acceleration[std::min(upAxis, 2u)] = info.gravityForce * units;
    out.acceleration[3] = std::max(info.dragCoefficient, 0.f);
    if (info.useTurbulence) {
      out.turbulence[0] = info.turbulenceForce * units;
      // (Waves a centimetre times units a centimetre, as RTX Remix has it.)
      out.turbulence[1] = info.turbulenceFrequency * units;
    }
    out.turbulence[2] = info.enableMotionTrail ? std::max(info.motionTrailMultiplier, 0.f) : 0.f;
    out.turbulence[3] = 25 * units; // edges fade over a quarter of a metre
    if (info.enableCollisionDetection) {
      out.collision[0] = std::max(info.collisionThickness, 0.f) * units;
      out.collision[1] = info.collisionRestitution;
      out.collision[2] = float(std::min<uint32_t>(info.collisionMode, 2) + 1);
    }
    if (material) {
      std::copy_n(material->tint, 3, out.tint);
      std::copy_n(material->emission, 3, out.emission);
    }
    out.tint[3] = additive ? 0.f : 1.f;
    const float *position = &info.attractorPosition.x;
    if (info.attractorForce != 0) {
      std::copy_n(position, 3, out.attractor);
      out.attractor[3] = info.attractorForce * units;
      out.limit[3] = info.attractorRadius * units;
    }
    for (uint32_t c = 0; c < 3; ++c)
      out.limit[c] = std::max(at(info.maxVelocity, c, 0, 0.f), 0.f) * units;
    if (material && info.spriteSheetMode) {
      out.sheet[0] = std::max<uint32_t>(material->columns, 1);
      out.sheet[1] = std::max<uint32_t>(material->rows, 1);
      out.sheet[2] = std::min<uint32_t>(info.spriteSheetMode, 2);
    }
    out.sheet[3] = info.randomFlipAxis & 3u;
    out.flags[0] = std::min<uint32_t>(info.billboardType, 3);
    out.flags[2] = (info.alignParticlesToVelocity ? 1u : 0u) | (info.enableMotionTrail ? 2u : 0u) |
                   (info.restrictVelocityX ? 4u : 0u) | (info.restrictVelocityY ? 8u : 0u) |
                   (info.restrictVelocityZ ? 16u : 0u);
    for (const auto &row : out.look)
      if (!std::isfinite(std::bit_cast<float>(row[2])) || !std::isfinite(std::bit_cast<float>(row[3])))
        return false;
    return finite(out.size[0], keys * 4) && finite(out.acceleration, 28);
  }

  float ParticleSystemRegistry::random() {
    m_state ^= m_state << 13;
    m_state ^= m_state >> 17;
    m_state ^= m_state << 5;
    return float(m_state >> 8) * (1.f / 16777216.f);
  }

  void ParticleSystemRegistry::submit(const remixapi_InstanceInfoParticleSystemEXT &info, const Matrix &model,
                                      std::shared_ptr<const Surface> surface, std::shared_ptr<Material> material,
                                      bool additive) {
    if (!surface || surface->indices.size() < 3)
      return;
    std::lock_guard lock(m_mutex);
    Emitter emitter;
    ParticleSystem constants;
    if (m_emitters.size() >= 65536 ||
        !resolveParticleSystem(info, material.get(), additive, m_units, m_upAxis, constants, emitter.scale))
      return;
    const uint64_t hash = hashOf(constants, material.get());
    auto system = std::find_if(m_systems.begin(), m_systems.end(), [&](const System &s) { return s.hash == hash; });
    if (system == m_systems.end())
      system = std::find_if(m_systems.begin(), m_systems.end(), [](const System &s) { return !s.hash; });
    if (system == m_systems.end()) {
      if (m_systems.size() >= maxParticleSystems)
        return;
      system = m_systems.insert(system, System{});
    }
    if (!system->hash)
      *system = {hash, constants, std::move(material), 0, m_time};
    emitter.life[0] = std::max(info.minTimeToLive, .01f);
    emitter.life[1] = std::max(info.maxTimeToLive, emitter.life[0]);
    system->ends = std::max(system->ends, m_clock + emitter.life[1] + .5);
    emitter.system = uint32_t(system - m_systems.begin());
    emitter.speed = info.initialVelocityFromNormal * m_units;
    emitter.cosCone = std::cos(std::clamp(info.initialVelocityConeAngleDegrees, 0.f, 180.f) * (pi / 180));
    emitter.rotation = info.initialRotationDeviationDegrees * (pi / 180);
    emitter.rate = info.spawnRatePerSecond;
    emitter.burst = std::max(info.spawnBurstDuration, 0.f);
    emitter.model = model;
    emitter.surface = std::move(surface);
    m_emitters.push_back(std::move(emitter));
  }

  ParticleSystemFrame ParticleSystemRegistry::publish(const PublishSettings &settings) {
    std::lock_guard lock(m_mutex);
    ParticleSystemFrame frame;
    frame.enabled = settings.enabled;
    m_enabled.store(settings.enabled, std::memory_order_relaxed);
    m_units = .01f / std::max(settings.metersPerUnit, 1e-6f);
    m_upAxis = settings.upAxis;
    if (!settings.enabled) {
      m_emitters.clear();
      m_systems.clear();
      return frame;
    }
    frame.seconds = float(std::clamp(settings.seconds, 0.0, .25));
    frame.capacity = settings.capacity;
    const float step = frame.seconds * std::max(settings.timeScale, 0.f);
    m_clock += step;
    m_time += frame.seconds;
    // How many each emitter makes: its rate over the frame, the fraction by
    // chance, so any number of short-lived emitters give the rate they ask for.
    std::vector<float> expected(m_emitters.size());
    double wanted = 0;
    for (size_t i = 0; i < expected.size(); ++i) {
      const auto &e = m_emitters[i];
      expected[i] = e.burst <= 0                              ? e.rate * frame.seconds
                    : m_time >= m_systems[e.system].nextBurst ? e.rate * e.burst
                                                              : 0;
      wanted += expected[i] = std::min(expected[i], 1e6f);
    }
    for (const auto &e : m_emitters)
      if (auto &system = m_systems[e.system]; e.burst > 0 && m_time >= system.nextBurst)
        system.nextBurst = m_time + e.burst;
    // Past the budget each makes its share.
    const float kept = wanted > settings.spawnBudget ? float(settings.spawnBudget / wanted) : 1.f;
    frame.births.reserve(std::min<size_t>(size_t(wanted * kept) + 16, settings.spawnBudget));
    for (size_t i = 0; i < expected.size(); ++i) {
      const auto &e = m_emitters[i];
      const auto &m = e.model;
      const auto &surface = *e.surface;
      const uint32_t count = uint32_t(expected[i] * kept + random());
      for (uint32_t n = 0; n < count && frame.births.size() < settings.spawnBudget; ++n) {
        // A point of one of its triangles, and that one's side out.
        const size_t triangles = surface.indices.size() / 3;
        const size_t triangle = std::min(size_t(random() * float(triangles)), triangles - 1);
        float corners[3][3], u = random(), v = random();
        bool valid = true;
        if (u + v > 1)
          u = 1 - u, v = 1 - v;
        for (int c = 0; c < 3; ++c) {
          const uint32_t index = surface.indices[triangle * 3 + c];
          if (!(valid = valid && index < surface.vertices.size()))
            break;
          const float *p = surface.vertices[index].position;
          for (int r = 0; r < 3; ++r)
            corners[c][r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
        }
        if (!valid)
          continue;
        float a[3], b[3], point[3], axis[3];
        for (int r = 0; r < 3; ++r) {
          a[r] = corners[1][r] - corners[0][r];
          b[r] = corners[2][r] - corners[0][r];
          point[r] = corners[0][r] + a[r] * u + b[r] * v;
        }
        const auto normalize = [](float (&w)[3], const float (&other)[3]) {
          const float length = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
          for (int r = 0; r < 3; ++r)
            w[r] = length > 1e-20f ? w[r] / length : other[r];
        };
        const float up[3] = {m_upAxis == 0 ? 1.f : 0.f, m_upAxis == 1 ? 1.f : 0.f, m_upAxis >= 2 ? 1.f : 0.f};
        for (int r = 0; r < 3; ++r)
          axis[r] = a[(r + 1) % 3] * b[(r + 2) % 3] - a[(r + 2) % 3] * b[(r + 1) % 3];
        normalize(axis, up);
        // Within the cone about it.
        const float z = 1 + (e.cosCone - 1) * random(), phi = random() * 2 * pi;
        const float radius = std::sqrt(std::max(0.f, 1 - z * z));
        const int least = std::abs(axis[0]) < .6f ? 0 : 1;
        float side[3] = {0, 0, 0}, other[3];
        side[(least + 1) % 3] = -axis[(least + 2) % 3];
        side[(least + 2) % 3] = axis[(least + 1) % 3];
        normalize(side, up);
        for (int r = 0; r < 3; ++r)
          other[r] = axis[(r + 1) % 3] * side[(r + 2) % 3] - axis[(r + 2) % 3] * side[(r + 1) % 3];
        SystemParticle p;
        // Born at any time of the frame, and moved since.
        p.position[3] = random() * step;
        for (int r = 0; r < 3; ++r) {
          p.velocity[r] = (axis[r] * z + (side[r] * std::cos(phi) + other[r] * std::sin(phi)) * radius) * e.speed;
          p.position[r] = point[r] + p.velocity[r] * p.position[3];
        }
        p.velocity[3] = e.life[0] + (e.life[1] - e.life[0]) * random();
        p.data[0] = e.scale;
        p.data[1] = (random() * 2 - 1) * e.rotation;
        p.data[2] = random();
        p.light[2] = e.system;
        if (finite(p.position, 8))
          frame.births.push_back(p);
      }
    }
    frame.dropped = kept < 1 ? uint32_t(wanted) - uint32_t(std::min(double(frame.births.size()), wanted)) : 0;
    m_emitters.clear();
    for (auto &system : m_systems) {
      // Its last particle gone, the place is free.
      if (system.hash && m_clock > system.ends)
        system = {};
      frame.systems.push_back(system.constants);
      frame.systems.back().emission[3] = step;
      frame.systems.back().turbulence[2] *= std::min(step, 1.f / 30);
      frame.materials.push_back(system.material);
      frame.live += system.hash != 0;
    }
    return frame;
  }

  void ParticleSystemRegistry::reset() {
    std::lock_guard lock(m_mutex);
    m_enabled = false;
    m_emitters.clear();
    m_systems.clear();
  }

  ParticleSystemRegistry &particleSystems() {
    static ParticleSystemRegistry registry;
    return registry;
  }
} // namespace remix::scene
