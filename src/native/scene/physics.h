#pragma once
#include <remix/remix_physics_ext.h>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

// Physics effects (remix_physics_ext.h): the CPU registry of explosions and
// splashes the API and the developer UI share, published each Present to the
// simulations (physics/flow_simulation.h, physics/physx_world.h), and the
// volume the Flow simulation hands the renderer (FlowVolume). No GPU state
// lives here.
namespace remix::scene {
  inline constexpr uint32_t maxExplosionsLimit = 64;
  // Volume sources a frame takes at most (rtx.native.physics.flow.maxSources).
  inline constexpr uint32_t maxSourcesLimit = 1024;
  // Splashes a frame takes at most: the rest are dropped.
  inline constexpr uint32_t maxSplashesPerFrame = 64;
  // Volume boxes a frame traces (pathtrace Frame.flowBoxes).
  inline constexpr uint32_t flowVolumeSlots = 8;
  // Entries of the temperature to radiance table (Frame.flowEmission).
  inline constexpr uint32_t flowEmissionEntries = 16;

  // A null message: valid.
  const char *validateExplosion(const remixapi_ExplosionInfoEXT &info);
  const char *validateVolumeSource(const remixapi_VolumeSourceEXT &source);
  const char *validateSplash(const remixapi_SplashInfoEXT &info);

  struct Explosion {
    uint64_t handle = 0;
    uint32_t flags = 0, seed = 0;
    float position[3] = {}; // world units
    float velocity[3] = {}; // world units/s
    float radius = 1, energy = 1, duration = .15f, smoke = 1;
    double age = 0;         // seconds since it started, at this frame
    bool emitting = false;  // its source runs this frame
    bool started = false;   // its first frame
  };

  // One frame's volume source (remixapi_VolumeSourceEXT), world units.
  struct VolumeSource {
    uint32_t flags = 0;
    float position[3] = {}, velocity[3] = {};
    float radius = 1, density = 1;
    uint64_t group = 0;
  };
  // The sources of one host group (not 0) so far: the bounds of their
  // spheres, and seconds since the last of them (a group goes after the
  // linger time without any).
  struct SourceGroup {
    uint64_t id = 0;
    float min[3] = {}, max[3] = {};
    double idle = 0;
  };

  // A splash spawned since the previous frame (remixapi_SplashInfoEXT), world units.
  struct Splash {
    uint32_t kind = REMIXAPI_SPLASH_IMPACT_EXT, seed = 0;
    float position[3] = {}, velocity[3] = {};
    float radius = 1, energy = 1;
  };

  struct PhysicsFrame {
    bool enabled = false;
    double seconds = 0; // since the previous frame
    uint64_t frame = 0;
    float metersPerUnit = 1;
    uint32_t upAxis = 2;
    std::vector<Explosion> explosions; // emitting or still visible
    std::vector<VolumeSource> sources;  // emitting this frame
    std::vector<SourceGroup> groups;    // seen within the linger time
    // Whether any source's smoke may still be visible (one emitted within
    // the linger time): the simulation keeps stepping.
    bool sourcesVisible = false;
    // Splashes spawned this frame (the splash simulation's; Flow ignores them).
    std::vector<Splash> splashes;
    bool empty() const { return explosions.empty() && sources.empty() && !sourcesVisible; }
  };

  // The simulated medium as the path tracer takes it. Each box is a dense
  // brick of cells (x fastest), the box spanning [min, max] in world units.
  // A cell is two words: a packHalf2x16 of (smoke density, temperature) in
  // Flow's units; and its light (physics/flow_volume.h lightFlowVolume):
  // the sun's transmittance through the smoke (10 bits unorm), the sky's
  // (10 bits), and the fire's light on it (12 bits, of the box's fireScale).
  struct FlowVolumeBox {
    float min[3] = {}, max[3] = {};
    uint32_t dims[3] = {};
    uint32_t offset = 0;   // first cell in FlowVolume::cells (in cells: two words each)
    float fireScale = 0;   // the fire light's 12 bits at full: per square metre (1 / (4 pi d^2), shadowed)
  };
  inline constexpr uint32_t flowCellWords = 2;
  struct FlowVolume {
    std::vector<FlowVolumeBox> boxes; // at most flowVolumeSlots
    std::vector<uint32_t> cells;      // flowCellWords a cell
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
    uint64_t step = 0; // the simulation step it shows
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
    std::shared_ptr<const FlowVolume> volume; // null: nothing to trace
    std::array<std::array<float, 4>, flowEmissionEntries> emission{}; // flowEmissionTable
    float temperatureMax = 2;
    float smokeDensity = .92f; // extinction per metre at density 1
    float smokeColor[3] = {.022f, .022f, .022f}; // the smoke's albedo: dark, sooty
    uint32_t marchSteps = 48;
  };

  class PhysicsRegistry {
  public:
    remixapi_ErrorCode create(const remixapi_ExplosionInfoEXT &info, remixapi_ExplosionHandleEXT *out);
    remixapi_ErrorCode destroy(remixapi_ExplosionHandleEXT handle);
    // This frame's volume sources, added to those of earlier calls since the
    // last publish (past maxSources, dropped).
    remixapi_ErrorCode emit(const remixapi_VolumeSourceEXT *sources, uint32_t count);
    // A splash at the next publish (past maxSplashesPerFrame, dropped).
    remixapi_ErrorCode spawn(const remixapi_SplashInfoEXT &info);
    // Every explosion and statistic gone (Shutdown).
    void reset();

    struct PublishSettings {
      bool enabled = true;
      double seconds = 0;
      uint32_t maxExplosions = 8;
      uint32_t maxSources = 256;
      bool splashes = false; // the splash simulation runs: splashes are published
      // Seconds an explosion stays after its source stops (its smoke fades).
      float linger = 8;
      float metersPerUnit = 1;
      uint32_t upAxis = 2;
    };
    PhysicsFrame publish(const PublishSettings &settings);

    // What the simulation reports after a frame.
    struct SimulationReport {
      uint32_t activeBlocks = 0, volumeBytes = 0, latencyFrames = 0;
      float milliseconds = 0;
    };
    void report(const SimulationReport &report);
    struct SplashReport {
      uint32_t splashes = 0, particles = 0, spray = 0;
      float milliseconds = 0;
    };
    void report(const SplashReport &report);
    // REMIXAPI_PHYSICS_*_EXT the runtime offers now.
    void setCapabilities(uint32_t flags, uint32_t maxExplosions);
    remixapi_PhysicsCapabilitiesEXT capabilities() const;
    remixapi_PhysicsStatisticsEXT statistics() const;

    // The developer UI's test explosion: asked for here, placed in front of
    // the camera by the runtime at its next Present (takeTestRequest).
    struct TestRequest {
      float energy = 1, distanceMeters = 6, radiusMeters = 2;
    };
    void requestTest(const TestRequest &request);
    bool takeTestRequest(TestRequest &request);
    // The UI's test splash: in front of the camera, on the surface below it.
    struct SplashTestRequest {
      uint32_t kind = REMIXAPI_SPLASH_IMPACT_EXT;
      float energy = 1, distanceMeters = 5, depthMeters = 1.5f;
    };
    void requestSplashTest(const SplashTestRequest &request);
    bool takeSplashTestRequest(SplashTestRequest &request);

  private:
    struct Entry {
      Explosion explosion;
      bool cancelled = false;
    };
    mutable std::mutex m_mutex;
    std::vector<Entry> m_entries; // oldest first
    std::vector<VolumeSource> m_sources; // since the last publish
    std::vector<Splash> m_splashes;      // since the last publish
    uint32_t m_maxSources = 256;
    std::vector<SourceGroup> m_groups;
    double m_sinceSource = 1e30; // seconds since a frame had a source
    remixapi_ExplosionHandleEXT m_next = 1;
    uint64_t m_frame = 0;
    uint32_t m_flags = 0, m_maxExplosions = 8;
    remixapi_PhysicsStatisticsEXT m_statistics{};
    bool m_testRequested = false;
    TestRequest m_test;
    bool m_splashTestRequested = false;
    SplashTestRequest m_splashTest;
  };

  // The process's registry: the API, the UI and the runtime.
  PhysicsRegistry &physics();
} // namespace remix::scene
