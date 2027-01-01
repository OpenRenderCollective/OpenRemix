#pragma once
#include "scene/types.h"
#include <remix/remix_c.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

// Particle systems attached to instances (remixapi_InstanceInfoParticleSystemEXT):
// what DrawInstance leaves for the frame, and the new particles each Present
// makes of it. Instances of one look (material, blending and every value that
// does not only matter at birth) share a system however many a host draws,
// each particle keeping its own scale, speed and life; the GPU moves, lights
// and draws the particles (particles/systems.h).
namespace remix::scene {
  inline constexpr uint32_t maxParticleSystems = 256;

  // particles/shaders/systems.glsl System, std430.
  struct ParticleSystem {
    static constexpr uint32_t keys = 16;
    static constexpr uint32_t linearColors = 32; // of flags[2] (systems.glsl SYSTEM_LINEAR)
    float size[keys][4] = {};
    uint32_t look[keys][4] = {};  // smallest and largest colour (RGBA8), spin (float bits)
    float acceleration[4] = {};   // world; w: drag
    float turbulence[4] = {};     // acceleration, waves a unit, trail (of a second's motion), soft distance
    float collision[4] = {};      // thickness, restitution, 0 none, 1 bounce, 2 stop, 3 die
    float tint[4] = {1, 1, 1, 1}; // w: 1 blended over, 0 added
    float emission[4] = {};       // w: the step, seconds
    float attractor[4] = {};
    float limit[4] = {}; // w: the attractor's radius
    uint32_t sheet[4] = {1, 1, 0, 0};
    uint32_t flags[4] = {}; // facing, texture, bits
  };
  static_assert(sizeof(ParticleSystem) == 656);
  // systems.glsl Particle.
  struct SystemParticle {
    float position[4] = {}; // w: age
    float velocity[4] = {}; // w: life
    float data[4] = {};     // scale, rotation, chance
    uint32_t light[4] = {}; // z: the system
  };
  static_assert(sizeof(SystemParticle) == 64);

  struct ParticleSystemFrame {
    bool enabled = false;
    float seconds = 0; // since the previous frame, unscaled
    uint32_t capacity = 0;
    std::vector<ParticleSystem> systems; // by index, unused ones empty
    std::vector<std::shared_ptr<Material>> materials;
    std::vector<SystemParticle> births;
    uint32_t live = 0;    // systems with particles
    uint32_t dropped = 0; // births past the spawn budget
  };

  // The system an instance asks for and its scale: false without one (no
  // particle ever). `units`: world units a centimetre, in which hosts give lengths.
  bool resolveParticleSystem(const remixapi_InstanceInfoParticleSystemEXT &info, const Material *material,
                             bool additive, float units, uint32_t upAxis, ParticleSystem &out, float &scale);

  class ParticleSystemRegistry {
  public:
    // Whether DrawInstance hands its particle systems over (last publish's).
    bool enabled() const { return m_enabled.load(std::memory_order_relaxed); }
    // One emitter of this frame: its particles are born on the surface.
    void submit(const remixapi_InstanceInfoParticleSystemEXT &info, const Matrix &model,
                std::shared_ptr<const Surface> surface, std::shared_ptr<Material> material, bool additive);
    struct PublishSettings {
      bool enabled = false;
      double seconds = 0;
      float timeScale = 1; // of the particles' motion and life; births follow real time, as RTX Remix's
      uint32_t capacity = 65536, spawnBudget = 8192;
      float metersPerUnit = 1;
      uint32_t upAxis = 2;
    };
    ParticleSystemFrame publish(const PublishSettings &settings);
    void reset();

  private:
    struct Emitter {
      uint32_t system = 0;
      float scale = 1, speed = 0, cosCone = 1, rotation = 0, life[2] = {};
      float rate = 0, burst = 0; // a second; seconds between bursts (0: steady)
      Matrix model{};
      std::shared_ptr<const Surface> surface;
    };
    struct System {
      uint64_t hash = 0; // 0: free
      ParticleSystem constants;
      std::shared_ptr<Material> material;
      double ends = 0; // the clock at which its last particle is gone
      double nextBurst = 0;
    };
    float random();
    mutable std::mutex m_mutex;
    std::atomic<bool> m_enabled{false};
    float m_units = .01f;
    uint32_t m_upAxis = 2;
    double m_clock = 0, m_time = 0; // scaled, real
    uint32_t m_state = 0x9e3779b9u;
    std::vector<Emitter> m_emitters;
    std::vector<System> m_systems;
  };

  ParticleSystemRegistry &particleSystems();
} // namespace remix::scene
