#pragma once
#include <remix/remix_physics_ext.h>
#include "scene/blood.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

// Physics effects (remix_physics_ext.h): the CPU registry of explosions the
// API and the developer UI share, published each Present to the simulation
// (physics/flow_simulation.h), and the volume the simulation hands the
// renderer (FlowVolume). No GPU state lives here.
namespace remix::scene {
  inline constexpr uint32_t maxExplosionsLimit = 64;
  // Volume sources a frame takes at most (rtx.native.physics.flow.maxSources).
  inline constexpr uint32_t maxSourcesLimit = 1024;
  // Volume boxes a frame traces (pathtrace Frame.flowBoxes).
  inline constexpr uint32_t flowVolumeSlots = 8;
  // Entries of the temperature to radiance table (Frame.flowEmission).
  inline constexpr uint32_t flowEmissionEntries = 16;

  // A null message: valid.
  const char *validateExplosion(const remixapi_ExplosionInfoEXT &info);
  const char *validateSplatter(const remixapi_SplatterInfoEXT &info);
  const char *validateVolumeSource(const remixapi_VolumeSourceEXT &source);

  struct Explosion {
    uint64_t handle = 0;
    uint32_t flags = 0, seed = 0;
    float position[3] = {}; // world units
    float velocity[3] = {}; // world units/s
    float radius = 1, energy = 1, duration = .15f, smoke = 1;
    double age = 0;        // seconds since it started, at this frame
    bool emitting = false; // its source runs this frame
    bool started = false;  // its first frame
  };

  // One frame's volume source (remixapi_VolumeSourceEXT), world units.
  struct VolumeSource {
    uint32_t flags = 0;
    float position[3] = {}, velocity[3] = {};
    float radius = 1, density = 1;
    uint64_t group = 0;
    float shade = 1; // of vapour: remixapi_VolumeSourceShadeEXT
  };
  // The sources of one host group (not 0) so far: the bounds of their
  // spheres, and seconds since the last of them (a group goes after the
  // linger time without any).
  struct SourceGroup {
    uint64_t id = 0;
    float min[3] = {}, max[3] = {};
    double idle = 0, age = 0; // since its last source, and its first
    // Of flame sources: the bounds are the last frame's with any (a fire moves).
    bool flame = false;
    bool vapour = false; // of vapour sources
  };

  // An emitter of fire, smoke or steam that a USD mod or scene places
  // (usd/submission.cpp), offered each frame it is drawn. World units.
  struct AuthoredEmitter {
    enum Kind : uint32_t { Fire, Smoke, Steam } kind = Fire;
    uint64_t id = 0; // the same each frame, another for each instance
    float position[3] = {}, velocity[3] = {};
    float radius = 1, strength = 1, shade = 1;
    float distance = 40; // metres from the camera it works within
  };

  struct PhysicsFrame {
    bool enabled = false;
    double seconds = 0; // since the previous frame
    uint64_t frame = 0;
    float metersPerUnit = 1;
    uint32_t upAxis = 2;
    std::vector<Explosion> explosions; // emitting or still visible
    std::vector<VolumeSource> sources; // emitting this frame
    std::vector<SourceGroup> groups;   // seen within the linger time
    // Whether any source's smoke may still be visible (one emitted within
    // the linger time): the simulation keeps stepping.
    bool sourcesVisible = false;
    // The frame's flame sources (VOLUME_SOURCE_FLAME), likewise.
    std::vector<VolumeSource> flames;
    bool flamesVisible = false;
    std::vector<Splatter> splatters;    // hits that threw blood since the last frame
    std::vector<VolumeSource> splashes; // what struck water since the last frame (VOLUME_SOURCE_SPLASH)
    std::vector<VolumeSource> vapours;  // the frame's vapour sources, like its flames
    bool vapoursVisible = false;
    std::vector<VolumeSource>
        pushes; // what moves the smoke (VOLUME_SOURCE_PUSH), and shots since the last frame (SHOT)
    // The explosions, the flames or the vapour alone, each as the frame of a
    // simulation of its own.
    PhysicsFrame smokeFrame() const;
    PhysicsFrame flameFrame() const;
    PhysicsFrame vapourFrame() const;
    bool empty() const { return explosions.empty() && sources.empty() && !sourcesVisible; }
  };

  // The simulated medium as the path tracer takes it: boxes of 8^3 bricks of
  // cells, of which only those with something in them are kept. A box starts
  // with its map, a word per brick (x fastest): where its brick is, in words
  // from the map's start, or for an empty one whether it touches a brick that is not (Near).
  // A brick is its largest smoke density and temperature (floats) and 512
  // cells, x fastest, a word each as Flow packs them (NvFlowBrickVolume.h):
  // from the low bits, the square root of the smoke over the largest (10
  // bits), the temperature over the largest (8, to the box's contrast), and
  // the sun's and the sky's transmittance through the smoke (7 each).
  struct FlowVolumeBox {
    float min[3] = {}, max[3] = {};
    uint32_t dims[3] = {}; // bricks
    uint32_t offset = 0;   // the map's first word in FlowVolume::cells
    float contrast = 1, meanSmoke = 0;
  };
  inline constexpr uint32_t flowBrickFar = 0, flowBrickNear = 1;
  // Flow's bricks as they lie in their buffer (NvFlowBrickExportParams.h): a
  // map's word above flowBrickNear is a brick's place in it, plus flowBrickFirst.
  inline constexpr uint32_t flowBrickFirst = 2, flowBrickHeader = 16, flowBrickWords = 516;
  // Ahead of a box's map: the address of the buffer its bricks are in.
  inline constexpr uint32_t flowMapPrefix = 2;
  struct FlowVolume {
    std::vector<FlowVolumeBox> boxes; // at most flowVolumeSlots
    std::vector<uint32_t> cells;      // the boxes' maps, each after its prefix
    // The bricks: in the renderer's own memory, which Flow wrote (its address,
    // and what keeps it while a frame reads it), or here, to be uploaded.
    uint64_t address = 0;
    std::shared_ptr<const void> owner;
    std::vector<uint32_t> bricks;
    // Where the fire is, for its lights: temperature-weighted centre (world),
    // spread (world units) and emitted power (linear RGB, the emission table's
    // radiance per metre integrated over the box's volume in cubic metres) of
    // each box.
    struct Glow {
      float centre[3] = {};
      float radius = 0;
      float power[3] = {};
    };
    std::vector<Glow> glows;
  };

  // Flow's temperature (0.. temperatureMax) to emitted radiance: blackbody
  // colour (kelvinMin at 0 to kelvinMax at temperatureMax) times an intensity
  // that rises from zero at the ignition temperature as the Stefan-Boltzmann
  // law's T^4, scaled so that temperatureMax emits `scale`.
  struct FlowEmission {
    float temperatureMax = 2, ignition = .1f;
    float kelvinMin = 1000, kelvinMax = 2600;
    float scale = 40;
  };
  std::array<std::array<float, 4>, flowEmissionEntries> flowEmissionTable(const FlowEmission &emission);
  // The table's radiance at temperature (linear between entries).
  std::array<float, 3> flowEmissionAt(const std::array<std::array<float, 4>, flowEmissionEntries> &table,
                                      float temperatureMax, float temperature);

  // What a frame traces of the simulation (NativeResources::flowRender): the
  // volume and how it is drawn (runtime/physics.cpp from the settings).
  struct FlowRender {
    // The explosions', the fires' and the vapour's (null: nothing to trace), at
    // most flowVolumeSlots boxes in all. Those of different ones may overlap.
    std::array<std::shared_ptr<const FlowVolume>, 3> volumes;
    uint64_t version = 0;                                             // changes when they do
    std::array<std::array<float, 4>, flowEmissionEntries> emission{}; // flowEmissionTable
    float temperatureMax = 2;
    // What each volume's smoke is: its extinction per metre at density 1, and
    // its albedo (dust: light enough to show its shape).
    struct Medium {
      float density = 3.5f;
      float colour[3] = {.38f, .35f, .31f};
      float soot = 0; // what the hottest gas takes of the light through it, per metre
    };
    std::array<Medium, 3> media;
    uint32_t marchSteps = 128; // at most, through a box
    // Explosions that began and things that struck water a moment ago, by
    // number (rising): each disturbs the water it is at once
    // (pathtrace/water.cpp). strength: the surface's speed, m/s.
    struct Blast {
      uint64_t serial = 0;
      float position[3] = {}, radius = 0, strength = 0;
    };
    std::vector<Blast> blasts;
    std::vector<Splatter> splatters; // the last hits that threw blood, likewise (scene/blood.h)
  };

  class PhysicsRegistry {
  public:
    remixapi_ErrorCode create(const remixapi_ExplosionInfoEXT &info, remixapi_ExplosionHandleEXT *out);
    remixapi_ErrorCode destroy(remixapi_ExplosionHandleEXT handle);
    // This frame's volume sources, added to those of earlier calls since the
    // last publish (past maxSources, dropped; flames are counted apart).
    remixapi_ErrorCode emit(const remixapi_VolumeSourceEXT *sources, uint32_t count);
    // Blood (scene/blood.h): a hit, every blood gone, and what became of a hit.
    remixapi_ErrorCode splatter(const remixapi_SplatterInfoEXT &info, remixapi_SplatterHandleEXT *out,
                                std::shared_ptr<BloodCanvas> *canvas = nullptr); // canvas: a new one, to be adopted
    remixapi_ErrorCode splash(remixapi_SplatterHandleEXT handle, float u, float v, float radius, float amount,
                              uint32_t seed, uint32_t flags);
    std::shared_ptr<BloodCanvas> canvas(remixapi_SplatterHandleEXT handle) const;
    uint64_t destroyCanvas(remixapi_SplatterHandleEXT handle); // its material (0: none)
    std::vector<uint64_t> clearSplatters();                    // the canvases' materials
    uint32_t splatterState(remixapi_SplatterHandleEXT handle) const;
    void splatterPlaced(uint64_t serial, bool placed);
    void splatterGone(uint64_t serial); // it made way for others
    // An emitter of a mod's, for this frame. publish takes the nearest few.
    void offer(const AuthoredEmitter &emitter);
    // Every explosion and statistic gone (Shutdown).
    void reset();

    struct PublishSettings {
      bool enabled = true;
      double seconds = 0;
      uint32_t maxExplosions = 8;
      uint32_t maxSources = 256;
      // Seconds an explosion stays after its source stops (its smoke fades).
      float linger = 8;
      float metersPerUnit = 1;
      uint32_t upAxis = 2;
      const float *eye = nullptr; // the camera's place (null: not known)
      float spriteScale = 1;      // a vapour source's sphere over its radius (FlowSettings)
      uint32_t maxAuthored = 12;  // emitters of mods at work at once
    };
    PhysicsFrame publish(const PublishSettings &settings);

    // What the simulation reports after a frame.
    struct SimulationReport {
      uint32_t activeBlocks = 0, volumeBytes = 0, latencyFrames = 0;
      float milliseconds = 0;
    };
    void report(const SimulationReport &report);
    // REMIXAPI_PHYSICS_*_EXT the runtime offers now.
    void setCapabilities(uint32_t flags, uint32_t maxExplosions);
    remixapi_PhysicsCapabilitiesEXT capabilities() const;
    // Whether a host has asked for them: it means to use the effects.
    bool asked() const { return m_asked; }
    remixapi_PhysicsStatisticsEXT statistics() const;

    // The developer UI's test explosion: asked for here, placed in front of
    // the camera by the runtime at its next Present (takeTestRequest).
    struct TestRequest {
      float energy = 1, distanceMeters = 6, radiusMeters = 2;
    };
    void requestTest(const TestRequest &request);
    bool takeTestRequest(TestRequest &request);

  private:
    struct Entry {
      Explosion explosion;
      bool cancelled = false;
    };
    mutable std::mutex m_mutex;
    mutable std::atomic<bool> m_asked{false};
    std::vector<Entry> m_entries; // oldest first
    std::vector<VolumeSource> m_sources, m_flames, m_vapours, m_pushes;
    std::vector<VolumeSource> m_splashes; // since the last publish
    std::vector<AuthoredEmitter> m_offered;
    std::vector<uint64_t> m_atWork;    // the authored ones the last frame took
    std::vector<Splatter> m_splatters; // since the last publish
    std::map<uint64_t, uint32_t> m_splatterStates;
    std::map<uint64_t, std::shared_ptr<BloodCanvas>> m_canvases;
    uint64_t m_nextSplatter = 1;
    uint32_t m_maxSources = 256;
    std::vector<SourceGroup> m_groups;
    double m_sinceSource = 1e30, m_sinceFlame = 1e30, m_sinceVapour = 1e30; // seconds since a frame had one
    remixapi_ExplosionHandleEXT m_next = 1;
    uint64_t m_frame = 0;
    uint32_t m_flags = 0, m_maxExplosions = 8;
    remixapi_PhysicsStatisticsEXT m_statistics{};
    bool m_testRequested = false;
    TestRequest m_test;
  };

  // The process's registry: the API, the UI and the runtime.
  PhysicsRegistry &physics();
} // namespace remix::scene
