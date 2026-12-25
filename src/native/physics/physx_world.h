#pragma once
#include "physics/flow_scene.h"
#include "scene/physics.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Splashes (remix_physics_ext.h SpawnSplashEXT): PhysX's position-based fluid on the GPU.
// PhysX's CPU libraries are linked in; its CUDA library, PhysXGpu_64, is loaded from beside
// the runtime at create, on the CUDA device that is the renderer's (by UUID). A worker thread
// owns the PhysX scene and steps it at a fixed rate; the Present thread hands it each frame's
// splashes and collision (step) and takes the latest particles it read back: PhysX never runs
// under the API's lock. Coordinates are the world's axes in metres (sceneScale), gravity
// along the scene's up axis.
namespace remix::physics {
  struct SplashSettings {
    float spacing = .05f;          // metres between the water's particles at rest
    uint32_t maxParticles = 32768; // water particles in all splashes (the oldest go first)
    uint32_t maxSpray = 16384;     // spray particles in all splashes
    float lifetime = 4;            // seconds a splash lasts at most
    float speed = 1;               // scale of the launch speeds
    float amount = 1;              // scale of the water a splash throws
    // PhysX's PBD material: water.
    float viscosity = .001f, surfaceTension = .00704f, cohesion = .0704f, vorticity = 10;
    // Diffuse (spray) particles: the kinetic energy from which water sheds them, their life.
    float sprayThreshold = 60, sprayLifetime = 1.2f;
    bool collision = true; // the scene's triangles around a splash
    // The water's surface: an isosurface of the water particles (PhysX's sparse grid
    // extractor, on smoothed positions stretched along their neighbours), in place of a drop a
    // particle. distance: from a particle's centre to the surface, in fluid rest offsets
    // (half the spacing). smoothing: Taubin passes over the mesh. anisotropy: how far a
    // particle stretches along a sheet or a stream.
    bool surface = true;
    float surfaceDistance = 2, surfaceAnisotropy = 5;
    uint32_t surfaceSmoothing = 4;
    uint32_t surfaceMaxTriangles = 262144;
  };

  // The scene's triangles near live splashes (world units), shared with the explosions'
  // gather; version changes when they do.
  struct SplashScene {
    const FlowTriangles *collision = nullptr;
    uint64_t collisionVersion = 0;
  };

  // What the frame draws: the particles' world positions, read back from the GPU at `step`.
  struct SplashParticles {
    std::vector<float> drops; // xyz each, live water
    std::vector<float> spray; // xyz each, PhysX's diffuse particles
    // The water's surface (SplashSettings::surface): triangles, 9 floats each (three corners),
    // wound outward, and the smoothed normal at each corner. Then drops is empty.
    std::vector<float> surface, surfaceNormals;
    bool hasSurface = false;
    float dropRadius = 0, sprayRadius = 0; // world units
    uint64_t step = 0;
  };

  // PhysXGpu_64's path: REMIX_PHYSX_GPU if set, else beside the runtime's own library.
  std::string defaultGpuLibrary();

  class PhysXWorld {
  public:
    // gpuLibrary: PhysXGpu_64's path. uuid: the renderer's device (zero: CUDA's first).
    static std::unique_ptr<PhysXWorld> create(const std::string &gpuLibrary, const uint8_t uuid[16],
                                              std::string &error);
    ~PhysXWorld();
    // This frame: its splashes (frame.splashes) and seconds go to the worker; returns what it
    // has read back last (null before the first step, or when no water is in the air).
    std::shared_ptr<const SplashParticles> step(const scene::PhysicsFrame &frame, const SplashSettings &settings,
                                                const SplashScene &scene);
    scene::PhysicsRegistry::SplashReport report() const;
    // Whether water is in the air: the runtime keeps its collision until it has fallen.
    bool active() const;

    struct State;
  private:
    PhysXWorld() = default;
    std::unique_ptr<State> m_state;
  };

  // A splash's particles at launch (pure, for tests): positions (metres, on a lattice of
  // `spacing`, none closer than that) and velocities (m/s), from its kind, energy and the
  // impactor's size and motion. up: the unit normal of the surface. At most `budget`.
  struct SplashLaunch {
    std::vector<float> positions, velocities; // xyz each
  };
  SplashLaunch launchSplash(const scene::Splash &splash, float metersPerUnit, const float up[3], float spacing,
                            float speed, float amount, uint32_t budget);
} // namespace remix::physics
