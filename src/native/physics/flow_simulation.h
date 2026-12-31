#pragma once
#include "physics/flow_scene.h"
#include "physics/flow_volume.h"
#include "scene/physics.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// NVIDIA Flow (third_party/physx): one sparse grid on Flow's own Vulkan
// device, on the GPU the renderer uses. A step runs a source for every emitting
// explosion, and writes the bricks of smoke and temperature into a buffer of
// the renderer's (FlowTarget). What they are, 64 bytes a brick, is read back
// a frame or two later and becomes a scene::FlowVolume.
namespace remix::physics {
  struct FlowSettings {
    float cellSize = .04f;      // metres
    uint32_t maxBlocks = 2560;  // Flow's sparse locations
    float stepsPerSecond = 60;  // simulation steps a second (the volume changes at most this often)
    double clock = -1;          // seconds, the same for every simulation; below 0: frames add up
    float phase = 0;            // when within a step this one steps, 0..1
    float smokeFade = .25f;     // per second
    float coolingRate = 20.f;   // temperature, exponential per second
    float buoyancy = 2.f;       // lift per unit temperature
    float dustWeight = .5f;     // sink per unit smoke (the dust settles and spreads on the ground)
    float burnRate = 1.2f;      // fuel burnt per unit burn (higher: a shorter fire)
    float heatPerBurn = 2.18f;  // temperature gained per unit burn
    float vorticity = 5.f;      // Flow's vorticity force scale
    float turbulence = 10.f;    // curl noise stirring the hot gas and the smoke, m/s^2
    float turbulenceSize = .8f; // its largest eddies, metres
    // How much less the gas glows for each unit of fuel still in it (e^-x): the
    // flame is the sheet where it burns, not a solid lump.
    float fuelDarkening = .5f;
    float burst = 1;             // how broken up a new blast is: 0 smooth balls
    float turbulenceSmoke = .5f; // its share where there is smoke but no heat
    float expansion = 6.f;       // the fireball's outward push per unit energy
    float smokePerBurn = 3.f;    // smoke made by burning fuel
    float sourceScale = .4f;     // the fireball's radius per explosion radius
    float dustSpread = 1.f;      // the ground ring's outward speed, explosion radii per 0.3 s
    float columnRise = 1.f;      // the column's upward speed, explosion radii per 0.25 s
    // Volume sources (the game's sprites): the sphere's radius per sprite
    // half-size, and the heat and the smoke of a source of density 1.
    float spriteScale = .39f, spriteHeat = 4.f, spriteSmoke = 4.f;
    // Flame sources: the temperature and the fuel of one of density 1.
    float flameHeat = 1.f, flameFuel = .5f;
    // Its sphere over its radius, and how unevenly it burns (0: steadily; 1:
    // in puffs, each source in its own time), which parts the fire into licks.
    float flameScale = 1.f, flameFlicker = 0.f;
    uint32_t maxBoxes = scene::flowVolumeSlots;
    float temperatureScale = 1, temperatureContrast = 1; // FlowVolumeLimits'
    scene::FlowEmission emission;
    // The smoke's own shadows, folded into its cells: the way to the sun
    // (unit, world), extinction per metre at smoke density 1.
    float toSun[3] = {0, 0, 1};
    float smokeDensity = 3.5f;
    // Vapour sources: the smoke, and the warmth that lifts it, of one of density 1.
    float vapourSmoke = 1.f, vapourHeat = 1.f;
    bool marked = false; // nothing burns: fuel is how dark the smoke is, told in place of its heat
  };

  // Something that moves the gas and adds none.
  struct FlowPush {
    float position[3] = {}, velocity[3] = {}; // world units, and those a second
    float radius = 1;                         // world units
    float firm = 1;                           // 0..1: how much of the velocity the gas takes on in a step
    bool cut = false;                         // the smoke in its way is gone (a shot)
    bool once = false;                        // of this frame alone: kept for the next step
  };

  // The scene around the explosions (runtime/physics.cpp): the triangles
  // smoke stays out of (version changes when they do) and, per explosion,
  // how far below it the ground is (world units, -1: none found).
  struct FlowSite {
    uint64_t handle = 0;
    float ground = -1;
  };
  struct FlowScene {
    const FlowTriangles *collision = nullptr;
    uint64_t collisionVersion = 0;
    std::vector<FlowSite> sites;
    std::vector<FlowPush> pushes;
    float ground(uint64_t handle) const {
      for (const auto &s : sites)
        if (s.handle == handle)
          return s.ground;
      return -1;
    }
  };

  // A buffer of the renderer's for a step's bricks, which Flow writes from its
  // own device (runtime/flow_targets.h).
  struct FlowTarget {
    uint64_t id = 0, address = 0, bytes = 0; // id 0: none
    // Its memory's handle (0: it has none), for a Flow that does not hold the
    // buffer, and what to call after the step: whether Flow took it.
    std::function<uint64_t(std::function<void(bool)> &after)> open;
    std::shared_ptr<const void> owner; // held while any of its bricks are to be read
  };
  // Of at least that many bytes, or none for now.
  using FlowTargetSource = std::function<FlowTarget(uint64_t bytes)>;

  class FlowSimulation {
  public:
    // Null with `error` set when Flow's Vulkan device cannot be created on
    // the GPU of that UUID (all zero: the first).
    static std::unique_ptr<FlowSimulation> create(const uint8_t (&deviceUuid)[16], bool computeQueue,
                                                  std::string &error);
    ~FlowSimulation();
    FlowSimulation(const FlowSimulation &) = delete;
    FlowSimulation &operator=(const FlowSimulation &) = delete;

    // Runs a few steps of nothing much, so that the grid's memory and the
    // pipelines are there before the first effect. Any thread, before step().
    void warm(const FlowSettings &settings);

    // One frame's step. Returns the newest volume read back (null while
    // nothing is visible); an empty frame stops stepping and clears the grid.
    std::shared_ptr<const scene::FlowVolume> step(const scene::PhysicsFrame &frame, const FlowSettings &settings,
                                                  const FlowScene &scene, const FlowTargetSource &targets = {});
    // The newest volume there is, between two steps: one step() read back and
    // that has been built since.
    std::shared_ptr<const scene::FlowVolume> newest();
    scene::PhysicsRegistry::SimulationReport report() const { return m_report; }

  private:
    struct State;
    explicit FlowSimulation(std::unique_ptr<State> state);
    std::unique_ptr<State> m_state;
    std::shared_ptr<const scene::FlowVolume> m_volume;
    scene::PhysicsRegistry::SimulationReport m_report;
  };
} // namespace remix::physics
