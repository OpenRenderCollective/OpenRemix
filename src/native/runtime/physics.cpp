// Physics effects (remix_physics_ext.h): each Present, before the frame's
// snapshot, the registry's explosions step NVIDIA Flow's simulation; the
// volume it read back and a sphere light for each of its fires go into the
// frame (NativeResources::flowRender, the API scene's lights). Its splashes
// go to PhysX (physics/physx_world.h), whose particles the frame draws as a
// mesh of drops the runtime owns.
#include "runtime/runtime.h"
#include "scene/physics.h"
#if REMIX_HAS_FLOW
#include "physics/flow_simulation.h"
#endif
#if REMIX_HAS_FLOW || REMIX_HAS_PHYSX
#include "physics/flow_scene.h"
#endif
#if REMIX_HAS_PHYSX
#include "physics/physx_world.h"
#include <future>
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <exception>
#include <unordered_map>

namespace remix {
  namespace {
#if REMIX_HAS_FLOW || REMIX_HAS_PHYSX
    // Triangles one explosion's smoke may meet, at most.
    constexpr size_t siteTriangles = 20000;

    // Surfaces' object-space bounds, computed here (Surface's own cache
    // belongs to the threads that pick and render).
    struct BoundsCache {
      struct Entry {
        std::weak_ptr<scene::Surface> surface;
        physics::FlowBounds bounds;
      };
      std::unordered_map<const scene::Surface *, Entry> entries;
      const physics::FlowBounds &get(const std::shared_ptr<scene::Surface> &surface) {
        auto &entry = entries[surface.get()];
        if (entry.surface.lock() != surface) {
          entry.surface = surface;
          auto &b = entry.bounds;
          for (int k = 0; k < 3; ++k)
            b.min[k] = 1e30f, b.max[k] = -1e30f;
          for (const auto &v : surface->vertices)
            for (int k = 0; k < 3; ++k)
              b.min[k] = std::min(b.min[k], v.position[k]), b.max[k] = std::max(b.max[k], v.position[k]);
        }
        return entry.bounds;
      }
      // Forget surfaces gone (a level change).
      void prune() {
        for (auto it = entries.begin(); it != entries.end();)
          it = it->second.surface.expired() ? entries.erase(it) : std::next(it);
      }
    };

    // An explosion's scene, gathered once when it starts: the triangles
    // within its smoke's reach (the static set's and this frame's opaque,
    // unskinned world draws) and how far below it the ground is.
    struct GatheredSite {
      uint64_t handle = 0;
      physics::FlowTriangles triangles;
      float ground = -1;
    };
    GatheredSite gatherSite(const NativeResources &resources, BoundsCache &cache, uint64_t handle,
                            const float position[3], float r, uint32_t upAxis) {
      GatheredSite site;
      site.handle = handle;
      physics::FlowBounds region;
      for (int k = 0; k < 3; ++k) {
        // Out along the ground to the dust's reach; up to the column's.
        const bool up = uint32_t(k) == upAxis;
        region.min[k] = position[k] - (up ? 1.6f : 3.f) * r;
        region.max[k] = position[k] + (up ? 4.f : 3.f) * r;
      }
      bool room = true;
      auto crop = [&](const std::shared_ptr<scene::Surface> &surface, const float *model, uint32_t firstIndex,
                      uint32_t indexCount, int64_t vertexOffset) {
        if (!room || !surface || surface->vertices.empty() || surface->indices.empty() || surface->bonesPerVertex)
          return;
        if (!physics::transformBounds(cache.get(surface), model).overlaps(region))
          return;
        // A draw's count of 0: all of its surface (as the raster passes take it).
        if (indexCount == 0)
          firstIndex = 0, indexCount = uint32_t(surface->indices.size());
        firstIndex = std::min<uint32_t>(firstIndex, uint32_t(surface->indices.size()));
        indexCount = std::min<uint32_t>(indexCount, uint32_t(surface->indices.size()) - firstIndex);
        room = physics::cropTriangles(surface->vertices[0].position, sizeof(scene::Vertex) / sizeof(float),
                                      surface->vertices.size(), surface->indices.data() + firstIndex, indexCount,
                                      vertexOffset, model, region, site.triangles, siteTriangles);
      };
      if (resources.staticDrawn())
        resources.forEachStatic([&](const scene::RetainedInstance &entry) {
          const auto mesh = resources.findMesh(entry.description.mesh);
          if (!mesh)
            return;
          auto each = [&](const scene::Matrix &model) {
            for (const auto &surface : mesh->surfaces)
              crop(surface, model.data(), 0, uint32_t(surface ? surface->indices.size() : 0), 0);
          };
          if (entry.locals.empty())
            each(entry.description.model);
          else
            for (const auto &local : entry.locals)
              each(scene::multiply(entry.description.model, local));
        });
      for (const auto &d : resources.draws()) {
        if (!d.traced() || d.viewModel || d.blend.enabled || d.bones || d.decal)
          continue;
        crop(d.surface, d.model.data(), d.firstIndex, d.indexCount, d.vertexOffset);
      }
      float down[3] = {};
      down[upAxis] = -1;
      site.ground = physics::castRay(site.triangles, position, down, 1.5f * r);
      return site;
    }
#endif
  } // namespace

  struct RemixNativeRuntime::PhysicsRuntime {
#if REMIX_HAS_FLOW
    std::unique_ptr<physics::FlowSimulation> simulation;
#endif
    bool failed = false;
    std::vector<remixapi_LightHandle> lights; // runtime-owned, by slot
#if REMIX_HAS_FLOW || REMIX_HAS_PHYSX
    BoundsCache bounds;
#endif
#if REMIX_HAS_PHYSX
    // Created on a thread of its own (PhysXGpu's load and CUDA's start take a while).
    std::unique_ptr<physics::PhysXWorld> splashes;
    std::future<std::unique_ptr<physics::PhysXWorld>> splashesPending;
    std::string splashError;
    bool splashFailed = false;
    // The scene around the splashes in the air, the oldest first.
    std::vector<GatheredSite> splashSites;
    physics::FlowTriangles splashCollision;
    uint64_t splashCollisionVersion = 0, splashSiteNext = 1;
    // The drawn water: one mesh of two surfaces (drops, spray) of icosahedra, `capacity`
    // particles each; drawn while particles are about.
    remixapi_MeshHandle splashMesh = nullptr;
    remixapi_MaterialHandle waterMaterial = nullptr, sprayMaterial = nullptr;
    uint32_t splashCapacity = 0;
    uint64_t splashStep = 0;
    // The water's surface: a soup of `surfaceCapacity` triangles (three corners each, the
    // unused ones collapsed), rewritten each step.
    remixapi_MeshHandle surfaceMesh = nullptr;
    uint32_t surfaceCapacity = 0;
    uint64_t surfaceStep = 0;
    std::shared_ptr<const physics::SplashParticles> splashParticles;
#endif
#if REMIX_HAS_FLOW
    std::vector<GatheredSite> sites;
    physics::FlowTriangles collision;
    uint64_t collisionVersion = 0;
#endif
  };

  void RemixNativeRuntime::PhysicsDeleter::operator()(PhysicsRuntime *physics) const { delete physics; }

  namespace {
    // Radiance of a sphere of radius `meters` that sends out `power` (a
    // volume's emission integrated over it, per steradian): its flux
    // 4 pi^2 r^2 L matches the volume's 4 pi P.
    float sphereRadiance(float power, float meters) { return power / (3.14159265f * std::max(meters * meters, 1e-6f)); }

#if REMIX_HAS_PHYSX
    // A drop: an icosahedron (its corners, unit length, are its normals; faces wound outward).
    constexpr uint32_t dropCornerCount = 12, dropFaceCount = 20;
    struct Icosahedron {
      float corners[dropCornerCount][3];
      uint32_t faces[dropFaceCount][3];
      Icosahedron() {
        const float g = 1.618034f, l = std::sqrt(1 + g * g);
        const float raw[dropCornerCount][3] = {{-1, g, 0}, {1, g, 0}, {-1, -g, 0}, {1, -g, 0}, {0, -1, g}, {0, 1, g},
                                               {0, -1, -g}, {0, 1, -g}, {g, 0, -1}, {g, 0, 1}, {-g, 0, -1}, {-g, 0, 1}};
        const uint32_t f[dropFaceCount][3] = {{0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11},
                                              {1, 5, 9}, {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8},
                                              {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8}, {3, 8, 9},
                                              {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}};
        for (uint32_t i = 0; i < dropCornerCount; ++i)
          for (int k = 0; k < 3; ++k)
            corners[i][k] = raw[i][k] / l;
        for (uint32_t i = 0; i < dropFaceCount; ++i) {
          const float *a = corners[f[i][0]], *b = corners[f[i][1]], *c = corners[f[i][2]];
          const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
          const float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
          const bool outward = n[0] * (a[0] + b[0] + c[0]) + n[1] * (a[1] + b[1] + c[1]) + n[2] * (a[2] + b[2] + c[2]) > 0;
          faces[i][0] = f[i][0];
          faces[i][1] = outward ? f[i][1] : f[i][2];
          faces[i][2] = outward ? f[i][2] : f[i][1];
        }
      }
    };
    const Icosahedron &dropShape() {
      static const Icosahedron shape;
      return shape;
    }
    // `capacity` drops' corners around `centres` (xyz each) of radius r; past the
    // centres, collapsed onto the first (no area, no reach).
    void dropCorners(const std::vector<float> &centres, float r, uint32_t capacity, std::vector<float> &out) {
      const auto &shape = dropShape();
      out.resize(size_t(capacity) * dropCornerCount * 3);
      const size_t n = std::min<size_t>(centres.size() / 3, capacity);
      const float rest[3] = {centres.size() >= 3 ? centres[0] : 0.f, centres.size() >= 3 ? centres[1] : 0.f,
                             centres.size() >= 3 ? centres[2] : 0.f};
      for (size_t i = 0; i < capacity; ++i) {
        const float *c = i < n ? &centres[i * 3] : rest;
        const float size = i < n ? r : 0.f;
        for (uint32_t v = 0; v < dropCornerCount; ++v)
          for (int k = 0; k < 3; ++k)
            out[(i * dropCornerCount + v) * 3 + k] = c[k] + shape.corners[v][k] * size;
      }
    }
#endif

  } // namespace

  void RemixNativeRuntime::destroyPhysics() {
    if (!m_physics)
      return;
    for (auto handle : m_physics->lights)
      if (handle)
        m_raster.destroyLight(handle);
#if REMIX_HAS_PHYSX
    auto &state = *m_physics;
    if (state.splashesPending.valid())
      state.splashes = state.splashesPending.get();
    state.splashes.reset();
    if (state.splashMesh)
      m_raster.destroyMesh(state.splashMesh);
    if (state.surfaceMesh)
      m_raster.destroyMesh(state.surfaceMesh);
    if (state.waterMaterial)
      m_raster.destroyMaterial(state.waterMaterial);
    if (state.sprayMaterial)
      m_raster.destroyMaterial(state.sprayMaterial);
#endif
    m_physics.reset();
  }

  void RemixNativeRuntime::publishPhysics() {
    const auto now = std::chrono::steady_clock::now();
    // At most 0.1 s a frame (as the simulation steps), and none while the
    // scene loads: a stall (a pipeline build, a level load) pauses the
    // explosions rather than ending them unseen.
    const double seconds = m_physicsClock == std::chrono::steady_clock::time_point{} || m_loading
                               ? 0.0
                               : std::min(std::chrono::duration<double>(now - m_physicsClock).count(), .1);
    m_physicsClock = now;
    if (!m_physics)
      m_physics.reset(new PhysicsRuntime);
    auto &state = *m_physics;
    const auto &settings = m_profiles.current();
    const auto &p = settings.physics;
    auto &registry = scene::physics();
    const bool traced = m_pathTracer && m_backend == config::Backend::PathTrace;

    // The UI's test explosion: in front of the camera (the world camera's
    // position and the direction its clip w grows along).
    scene::PhysicsRegistry::TestRequest test;
    if (registry.takeTestRequest(test) && m_raster.cameraValid()) {
      const auto world = scene::inverse(m_raster.view(REMIXAPI_CAMERA_TYPE_WORLD));
      const auto &clip = m_raster.camera(REMIXAPI_CAMERA_TYPE_WORLD);
      float forward[3] = {clip[3], clip[7], clip[11]};
      const float length = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2]);
      const float unitsPerMeter = 1.f / std::max(settings.trace.sceneScale, 1e-6f);
      if (length > 1e-12f) {
        remixapi_ExplosionInfoEXT info{};
        info.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
        const float d = test.distanceMeters * unitsPerMeter / length;
        info.position = {world[12] + forward[0] * d, world[13] + forward[1] * d, world[14] + forward[2] * d};
        info.radius = test.radiusMeters * unitsPerMeter;
        info.energy = std::clamp(test.energy, .1f, 10.f);
        info.smoke = 1;
        info.seed = registry.statistics().requested;
        registry.create(info, nullptr);
      }
    }

    const uint32_t upAxis = settings.trace.volumetricUpAxis < 3 ? settings.trace.volumetricUpAxis : m_particleUpAxis;
    // The UI's test splash: ahead of the camera along the ground, a little below it.
    // REMIX_SPLASH_TEST=<seconds> asks for one at that interval (scripted tests), cycling kinds.
    if (const char *every = std::getenv("REMIX_SPLASH_TEST"); every && std::atof(every) > 0) {
      static double since = 0, shotAge = 0;
      static uint32_t kind = 0, shots = 0;
      since += seconds;
      if (since >= std::atof(every)) {
        since = 0;
        scene::PhysicsRegistry::SplashTestRequest request;
        request.kind = kind++ % 3;
        request.energy = request.kind == REMIXAPI_SPLASH_PLUME_EXT ? 3.f : 1.f;
        registry.requestSplashTest(request);
        const auto stats = registry.statistics();
        std::fprintf(stderr, "[remix] test splash %u (kind %u), camera %d; live %u, water %u, spray %u, step %.2f ms\n",
                     shots + 1, request.kind, int(m_raster.cameraValid()), stats.splashes, stats.particles,
                     stats.sprayParticles, stats.splashMilliseconds);
        ++shots;
        shotAge = 0;
      }
      // REMIX_SPLASH_TEST_SHOTS=<folder>: each test splash captured as it rises and falls.
      if (const char *folder = std::getenv("REMIX_SPLASH_TEST_SHOTS"); folder && *folder && shots) {
        const double before = shotAge;
        shotAge += seconds;
        for (double at : {.3, .8})
          if (before < at && shotAge >= at) {
            const std::string path = std::string(folder) + "/splash-" + std::to_string(shots) + "-" +
                                     std::to_string(int(at * 10)) + ".png";
            requestScreenshot(path.c_str());
          }
      }
    }
    scene::PhysicsRegistry::SplashTestRequest splashTest;
    if (registry.takeSplashTestRequest(splashTest) && m_raster.cameraValid()) {
      const auto world = scene::inverse(m_raster.view(REMIXAPI_CAMERA_TYPE_WORLD));
      const auto &clip = m_raster.camera(REMIXAPI_CAMERA_TYPE_WORLD);
      float forward[3] = {clip[3], clip[7], clip[11]};
      forward[std::min(upAxis, 2u)] = 0;
      const float length = std::sqrt(forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2]);
      const float unitsPerMeter = 1.f / std::max(settings.trace.sceneScale, 1e-6f);
      if (length > 1e-12f) {
        remixapi_SplashInfoEXT info{};
        info.sType = REMIXAPI_STRUCT_TYPE_SPLASH_INFO_EXT;
        info.kind = std::min(splashTest.kind, uint32_t(REMIXAPI_SPLASH_WAKE_EXT));
        const float d = splashTest.distanceMeters * unitsPerMeter / length;
        float position[3] = {world[12] + forward[0] * d, world[13] + forward[1] * d, world[14] + forward[2] * d};
        position[std::min(upAxis, 2u)] -= splashTest.depthMeters * unitsPerMeter;
        info.position = {position[0], position[1], position[2]};
        info.radius = .15f * unitsPerMeter;
        info.energy = std::clamp(splashTest.energy, .1f, 10.f);
        info.seed = registry.statistics().splashRequested;
        registry.spawn(info);
        if (std::getenv("REMIX_SPLASH_TEST"))
          std::fprintf(stderr, "[remix] splash at %.1f %.1f %.1f, up %u\n", info.position.x, info.position.y,
                       info.position.z, upAxis);
      }
    }

    scene::PhysicsRegistry::PublishSettings publish;
    publish.enabled = p.flowEnabled && !state.failed;
    publish.seconds = seconds;
    publish.maxExplosions = p.maxExplosions;
    publish.maxSources = p.maxSources;
    publish.linger = p.linger;
    publish.metersPerUnit = settings.trace.sceneScale;
    publish.upAxis = upAxis;
#if REMIX_HAS_PHYSX
    // Splashes are taken once PhysX is up (until then the host keeps its own).
    publish.splashes = p.splashEnabled && state.splashes != nullptr;
#endif
#if !REMIX_HAS_FLOW
    publish.enabled = false;
#endif
    const auto frame = registry.publish(publish);

    scene::FlowRender render;
    render.temperatureMax = p.temperatureMax;
    render.smokeDensity = p.smokeDensity;
    std::copy(std::begin(p.smokeColor), std::end(p.smokeColor), render.smokeColor);
    render.marchSteps = p.marchSteps;
    scene::FlowEmission emission;
    emission.temperatureMax = p.temperatureMax;
    emission.ignition = p.ignition;
    emission.kelvinMin = p.kelvinMin;
    emission.kelvinMax = p.kelvinMax;
    emission.scale = p.emissionScale;
    render.emission = scene::flowEmissionTable(emission);

    uint32_t flags = 0;
#if REMIX_HAS_FLOW
    if (publish.enabled && !frame.empty() && !state.simulation) {
      VkPhysicalDeviceIDProperties id{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
      uint8_t uuid[16] = {};
      if (m_physicalDevice) {
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
        std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID), uuid);
      }
      std::string error;
      state.simulation = physics::FlowSimulation::create(uuid, error);
      if (!state.simulation) {
        state.failed = true;
        std::fprintf(stderr, "[remix] Flow explosions are off: %s\n", error.c_str());
      }
    }
    if (state.simulation) {
      const float metersPerUnitFlow = std::max(settings.trace.sceneScale, 1e-6f);
      physics::FlowSettings flow;
      flow.cellSize = p.cellSize;
      flow.maxBlocks = p.maxBlocks;
      flow.stepsPerSecond = p.stepsPerSecond;
      flow.smokeFade = p.smokeFade;
      flow.coolingRate = p.coolingRate;
      flow.buoyancy = p.buoyancy;
      flow.vorticity = p.vorticity;
      flow.expansion = p.expansion;
      flow.smokePerBurn = p.smokePerBurn;
      flow.sourceScale = p.sourceScale;
      flow.dustWeight = p.dustWeight;
      flow.burnRate = p.burnRate;
      flow.heatPerBurn = p.heatPerBurn;
      flow.dustSpread = p.dustSpread;
      flow.columnRise = p.columnRise;
      flow.spriteScale = p.spriteScale;
      flow.spriteHeat = p.spriteHeat;
      flow.spriteSmoke = p.spriteSmoke;
      flow.maxCells = p.maxCells;
      flow.emission = emission;
      flow.smokeDensity = p.smokeDensity;
      {
        std::lock_guard lock(m_physicsSunLock);
        std::copy(std::begin(m_physicsSun), std::end(m_physicsSun), flow.toSun);
      }

      // Each explosion's and source group's scene: gathered as it starts,
      // dropped as it ends. Groups' sites are told apart by the top bit.
      constexpr uint64_t groupSite = 1ull << 63;
      auto live = [&](uint64_t handle) {
        if (handle & groupSite)
          return std::any_of(frame.groups.begin(), frame.groups.end(),
                             [&](const scene::SourceGroup &g) { return (g.id | groupSite) == handle; });
        return std::any_of(frame.explosions.begin(), frame.explosions.end(),
                           [&](const scene::Explosion &e) { return e.handle == handle; });
      };
      auto known = [&](uint64_t handle) {
        return std::any_of(state.sites.begin(), state.sites.end(),
                           [&](const GatheredSite &site) { return site.handle == handle; });
      };
      bool changed = false;
      const size_t before = state.sites.size();
      std::erase_if(state.sites, [&](const GatheredSite &site) { return !live(site.handle); });
      changed |= state.sites.size() != before;
      auto gather = [&](uint64_t handle, const float position[3], float radius) {
        if (state.sites.empty())
          state.bounds.prune();
        state.sites.push_back(gatherSite(m_raster, state.bounds, handle, position, radius, frame.upAxis));
        changed = true;
        if (const char *v = std::getenv("REMIX_FLOW_PROFILE"); v && *v == '1')
          std::fprintf(stderr, "[remix] flow site %llx: %zu triangles, ground %.3g (radius %.3g, up %u, static %d, %zu draws)\n",
                       (unsigned long long)handle, state.sites.back().triangles.count(), state.sites.back().ground,
                       radius, frame.upAxis, int(m_raster.staticDrawn()), m_raster.draws().size());
      };
      for (const auto &e : frame.explosions)
        if (!known(e.handle))
          gather(e.handle, e.position, e.radius);
      // A group's reach: what its sources have covered, and at least a few
      // metres (a smoke grenade's cloud grows well past its first puffs).
      const float reachMin = 1.5f / metersPerUnitFlow;
      for (const auto &g : frame.groups)
        if (!known(g.id | groupSite)) {
          float centre[3], extent = 0;
          for (int k = 0; k < 3; ++k) {
            centre[k] = (g.min[k] + g.max[k]) * .5f;
            extent = std::max(extent, (g.max[k] - g.min[k]) * .5f);
          }
          gather(g.id | groupSite, centre, std::max(extent, reachMin));
        }
      if (changed) {
        state.collision.positions.clear();
        for (const auto &site : state.sites)
          state.collision.positions.insert(state.collision.positions.end(), site.triangles.positions.begin(),
                                           site.triangles.positions.end());
        ++state.collisionVersion;
      }
      physics::FlowScene scene;
      if (p.collision) {
        scene.collision = &state.collision;
        scene.collisionVersion = state.collisionVersion;
      }
      for (const auto &site : state.sites)
        scene.sites.push_back({site.handle, site.ground});
      render.volume = state.simulation->step(frame, flow, scene);
      registry.report(state.simulation->report());
    }
    if (p.flowEnabled && !state.failed)
      flags |= REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT;
#endif
#if REMIX_HAS_PHYSX
    if (p.splashEnabled && !state.splashFailed && !state.splashes && !state.splashesPending.valid()) {
      std::array<uint8_t, 16> uuid{};
      if (m_physicalDevice) {
        VkPhysicalDeviceIDProperties id{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
        std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID), uuid.begin());
      }
      auto *error = &state.splashError;
      state.splashesPending = std::async(std::launch::async, [uuid, error] {
        return physics::PhysXWorld::create(physics::defaultGpuLibrary(), uuid.data(), *error);
      });
    }
    if (state.splashesPending.valid() &&
        state.splashesPending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      state.splashes = state.splashesPending.get();
      if (!state.splashes) {
        state.splashFailed = true;
        std::fprintf(stderr, "[remix] PhysX splashes are off: %s\n", state.splashError.c_str());
      } else {
        std::fprintf(stderr, "[remix] PhysX splashes: GPU particles on (%s)\n", physics::defaultGpuLibrary().c_str());
      }
    }
    if (state.splashes && p.splashEnabled) {
      const float unitsPerMeter = 1.f / std::max(settings.trace.sceneScale, 1e-6f);
      // Each new splash's scene, without the water's own surface (its triangles lie
      // flat at the splash's height: the water falls back through it).
      bool changed = false;
      for (const auto &splash : frame.splashes) {
        if (!p.splashCollision)
          break;
        auto site = gatherSite(m_raster, state.bounds, state.splashSiteNext++, splash.position,
                               std::max(splash.radius, 1.5f * unitsPerMeter), upAxis);
        const float surface = splash.position[upAxis], tolerance = .05f * unitsPerMeter;
        auto &t = site.triangles.positions;
        size_t kept = 0;
        for (size_t i = 0; i + 9 <= t.size(); i += 9) {
          bool flat = true;
          for (int v = 0; v < 3; ++v)
            flat &= std::fabs(t[i + v * 3 + upAxis] - surface) < tolerance;
          if (flat)
            continue;
          std::copy(t.begin() + ptrdiff_t(i), t.begin() + ptrdiff_t(i + 9), t.begin() + ptrdiff_t(kept));
          kept += 9;
        }
        t.resize(kept);
        state.splashSites.push_back(std::move(site));
        if (state.splashSites.size() > 6)
          state.splashSites.erase(state.splashSites.begin());
        changed = true;
      }
      if (frame.splashes.empty() && !state.splashSites.empty() && !state.splashes->active()) {
        state.splashSites.clear();
        changed = true;
      }
      if (changed) {
        state.splashCollision.positions.clear();
        for (const auto &site : state.splashSites)
          state.splashCollision.positions.insert(state.splashCollision.positions.end(),
                                                 site.triangles.positions.begin(), site.triangles.positions.end());
        ++state.splashCollisionVersion;
      }
      physics::SplashSettings splash;
      splash.spacing = p.splashSpacing;
      splash.maxParticles = p.splashMaxParticles;
      splash.maxSpray = p.splashMaxSpray;
      splash.lifetime = p.splashLifetime;
      splash.speed = p.splashSpeed;
      splash.amount = p.splashAmount;
      splash.viscosity = p.splashViscosity;
      splash.surfaceTension = p.splashSurfaceTension;
      splash.cohesion = p.splashCohesion;
      splash.vorticity = p.splashVorticity;
      splash.sprayThreshold = p.splashSprayThreshold;
      splash.sprayLifetime = p.splashSprayLifetime;
      splash.collision = p.splashCollision;
      splash.surface = p.splashSurface;
      splash.surfaceDistance = p.splashSurfaceDistance;
      splash.surfaceAnisotropy = p.splashSurfaceAnisotropy;
      splash.surfaceSmoothing = p.splashSurfaceSmoothing;
      splash.surfaceMaxTriangles = p.splashSurfaceMaxTriangles;
      physics::SplashScene splashScene;
      splashScene.collision = state.splashSites.empty() ? nullptr : &state.splashCollision;
      splashScene.collisionVersion = state.splashSites.empty() ? 0 : state.splashCollisionVersion;
      state.splashParticles = state.splashes->step(frame, splash, splashScene);
      registry.report(state.splashes->report());
      flags |= REMIXAPI_PHYSICS_GPU_PARTICLES_EXT;
    } else {
      state.splashParticles = nullptr;
    }
    // The drawn water: its surface, or drops of water, and flecks of spray (an icosahedron a
    // particle).
    if (const auto &particles = state.splashParticles;
        particles && !(particles->drops.empty() && particles->spray.empty() && particles->surface.empty())) {
      try {
        if (!state.waterMaterial) {
          remixapi_MaterialInfoTranslucentEXT translucent{};
          translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
          translucent.refractiveIndex = 1.333f;
          translucent.transmittanceColor = {.93f, .97f, .98f};
          translucent.transmittanceMeasurementDistance = 1;
          remixapi_MaterialInfo material{};
          material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
          material.pNext = &translucent;
          material.hash = 0x53504c4153480001ull; // "SPLASH"
          m_raster.createMaterial(material, state.waterMaterial);
        }
        // Spray is water too: as an opaque material its tiny, ever-moving flecks shade black in
        // the path tracer.
        if (!state.sprayMaterial) {
          remixapi_MaterialInfoTranslucentEXT translucent{};
          translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
          translucent.refractiveIndex = 1.333f;
          translucent.transmittanceColor = {p.splashSprayColor[0], p.splashSprayColor[1], p.splashSprayColor[2]};
          translucent.transmittanceMeasurementDistance = .05f;
          remixapi_MaterialInfo material{};
          material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
          material.pNext = &translucent;
          material.hash = 0x53504c4153480002ull;
          m_raster.createMaterial(material, state.sprayMaterial);
        }
        if (!particles->surface.empty()) {
          const uint32_t triangles = uint32_t(particles->surface.size() / 9);
          uint32_t capacity = std::max(state.surfaceCapacity, 4096u);
          while (capacity < triangles)
            capacity *= 2;
          std::vector<float> positions(size_t(capacity) * 9), normals(size_t(capacity) * 9);
          std::copy(particles->surface.begin(), particles->surface.end(), positions.begin());
          std::copy(particles->surfaceNormals.begin(), particles->surfaceNormals.end(), normals.begin());
          for (size_t i = particles->surface.size(); i < positions.size(); i += 3)
            for (int k = 0; k < 3; ++k) {
              positions[i + k] = particles->surface[k];
              normals[i + k] = k == int(std::min(upAxis, 2u)) ? 1.f : 0.f;
            }
          if (capacity != state.surfaceCapacity || !state.surfaceMesh) {
            if (state.surfaceMesh)
              m_raster.destroyMesh(state.surfaceMesh);
            state.surfaceMesh = nullptr;
            state.surfaceCapacity = capacity;
            std::vector<remixapi_HardcodedVertex> vertices(size_t(capacity) * 3);
            std::vector<uint32_t> indices(vertices.size());
            for (size_t i = 0; i < vertices.size(); ++i) {
              for (int k = 0; k < 3; ++k) {
                vertices[i].position[k] = positions[i * 3 + k];
                vertices[i].normal[k] = normals[i * 3 + k];
              }
              vertices[i].color = 0xffffffffu;
              indices[i] = uint32_t(i);
            }
            remixapi_MeshInfoSurfaceTriangles surface{};
            surface.vertices_values = vertices.data();
            surface.vertices_count = vertices.size();
            surface.indices_values = indices.data();
            surface.indices_count = indices.size();
            surface.material = state.waterMaterial;
            remixapi_MeshInfo mesh{};
            mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
            mesh.hash = 0x53504c4153480200ull + capacity;
            mesh.surfaces_values = &surface;
            mesh.surfaces_count = 1;
            m_raster.createMesh(mesh, state.surfaceMesh);
            state.surfaceStep = particles->step;
          } else if (particles->step != state.surfaceStep) {
            state.surfaceStep = particles->step;
            const remixapi_MeshVerticesEXT update{0, capacity * 3, positions.data(), normals.data(), nullptr};
            m_raster.updateMeshVertices(state.surfaceMesh, 1, &update);
          }
          if (state.surfaceMesh) {
            remixapi_InstanceInfo instance{};
            instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
            instance.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_MOTION_BLUR;
            instance.mesh = state.surfaceMesh;
            instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1;
            m_raster.drawInstance(instance);
          }
        }
        if (!(particles->drops.empty() && particles->spray.empty())) {
          const uint32_t needed = uint32_t(std::max(particles->drops.size(), particles->spray.size()) / 3);
          uint32_t capacity = std::max(state.splashCapacity, 1024u);
          while (capacity < needed)
            capacity *= 2;
          const float dropRadius = particles->dropRadius * p.splashDropScale;
          const float sprayRadius = particles->sprayRadius * p.splashSprayScale;
          std::vector<float> drops, spray;
          if (capacity != state.splashCapacity || !state.splashMesh) {
            // A new mesh of this many particles a surface (the old one goes).
            if (state.splashMesh)
              m_raster.destroyMesh(state.splashMesh);
            state.splashMesh = nullptr;
            state.splashCapacity = capacity;
            dropCorners(particles->drops, dropRadius, capacity, drops);
            dropCorners(particles->spray, sprayRadius, capacity, spray);
            const auto &shape = dropShape();
            std::vector<uint32_t> indices(size_t(capacity) * dropFaceCount * 3);
            for (uint32_t i = 0; i < capacity; ++i)
              for (uint32_t f = 0; f < dropFaceCount; ++f)
                for (int v = 0; v < 3; ++v)
                  indices[(size_t(i) * dropFaceCount + f) * 3 + v] = i * dropCornerCount + shape.faces[f][v];
            std::vector<remixapi_HardcodedVertex> dropVertices(size_t(capacity) * dropCornerCount),
                sprayVertices(size_t(capacity) * dropCornerCount);
            for (size_t i = 0; i < dropVertices.size(); ++i) {
              auto &d = dropVertices[i], &f = sprayVertices[i];
              for (int k = 0; k < 3; ++k) {
                d.position[k] = drops[i * 3 + k];
                f.position[k] = spray[i * 3 + k];
                d.normal[k] = f.normal[k] = shape.corners[i % dropCornerCount][k];
              }
              d.color = f.color = 0xffffffffu;
            }
            remixapi_MeshInfoSurfaceTriangles surfaces[2]{};
            surfaces[0].vertices_values = dropVertices.data();
            surfaces[0].vertices_count = dropVertices.size();
            surfaces[0].indices_values = indices.data();
            surfaces[0].indices_count = indices.size();
            surfaces[0].material = state.waterMaterial;
            surfaces[1] = surfaces[0];
            surfaces[1].vertices_values = sprayVertices.data();
            surfaces[1].material = state.sprayMaterial;
            remixapi_MeshInfo mesh{};
            mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
            mesh.hash = 0x53504c4153480100ull + capacity;
            mesh.surfaces_values = surfaces;
            mesh.surfaces_count = 2;
            m_raster.createMesh(mesh, state.splashMesh);
            state.splashStep = particles->step;
          } else if (particles->step != state.splashStep) {
            state.splashStep = particles->step;
            dropCorners(particles->drops, dropRadius, capacity, drops);
            dropCorners(particles->spray, sprayRadius, capacity, spray);
            remixapi_MeshVerticesEXT update[2]{};
            update[0] = {0, capacity * dropCornerCount, drops.data(), nullptr, nullptr};
            update[1] = {1, capacity * dropCornerCount, spray.data(), nullptr, nullptr};
            m_raster.updateMeshVertices(state.splashMesh, 2, update);
          }
          if (state.splashMesh) {
            remixapi_InstanceInfo instance{};
            instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
            instance.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_MOTION_BLUR;
            instance.mesh = state.splashMesh;
            instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1;
            m_raster.drawInstance(instance);
          }
        }
      } catch (const std::exception &e) {
        std::fprintf(stderr, "[remix] splash drawing failed: %s\n", e.what());
        state.splashMesh = state.surfaceMesh = nullptr;
        state.splashCapacity = state.surfaceCapacity = 0;
      }
    }
#endif
    if (flags && traced)
      flags |= REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT;
    registry.setCapabilities(flags, p.maxExplosions);

    // The fires' light: a sphere light at each box's glow, or, before the
    // first volume has come back, at each new explosion (its expected flash).
    struct Glow {
      float centre[3], radius, radiance[3];
    };
    std::vector<Glow> glows;
    const float metersPerUnit = std::max(settings.trace.sceneScale, 1e-6f);
    const bool anyLight =
        std::any_of(frame.explosions.begin(), frame.explosions.end(),
                    [](const scene::Explosion &e) { return !(e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT); }) ||
        std::any_of(frame.sources.begin(), frame.sources.end(),
                    [](const scene::VolumeSource &v) { return v.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT; });
    if (anyLight && p.lightScale > 0) {
      if (render.volume)
        for (const auto &g : render.volume->glows) {
          if (g.power[0] + g.power[1] + g.power[2] <= 0)
            continue;
          // A sphere within the fire's spread: its light leaves from where most of it burns.
          const float radius = std::max(g.radius * .6f, p.cellSize / metersPerUnit);
          Glow glow{{g.centre[0], g.centre[1], g.centre[2]}, radius, {}};
          for (int c = 0; c < 3; ++c)
            glow.radiance[c] = sphereRadiance(g.power[c], radius * metersPerUnit) * p.lightScale;
          glows.push_back(glow);
        }
      for (const auto &e : frame.explosions) {
        if ((e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT) || e.age > .12)
          continue;
        bool covered = false;
        if (render.volume)
          for (const auto &b : render.volume->boxes)
            covered |= e.position[0] >= b.min[0] && e.position[0] <= b.max[0] && e.position[1] >= b.min[1] &&
                       e.position[1] <= b.max[1] && e.position[2] >= b.min[2] && e.position[2] <= b.max[2];
        if (covered)
          continue;
        // The flash: the emission table's hottest radiance over a sphere of a
        // third of the fireball, scaled by the energy.
        const float radius = e.radius * .35f;
        const auto &hot = render.emission.back();
        const float r = radius * metersPerUnit, volume = 4.18879f * r * r * r * .3f * e.energy;
        Glow glow{{e.position[0], e.position[1], e.position[2]}, radius, {}};
        for (int c = 0; c < 3; ++c)
          glow.radiance[c] = sphereRadiance(hot[c] * volume, r) * p.lightScale;
        glows.push_back(glow);
      }
    }
    if (glows.size() > state.lights.size())
      state.lights.resize(glows.size(), 0);
    for (size_t i = 0; i < state.lights.size(); ++i) {
      if (i >= glows.size()) {
        if (state.lights[i])
          m_raster.destroyLight(state.lights[i]);
        state.lights[i] = 0;
        continue;
      }
      const auto &g = glows[i];
      remixapi_LightInfoSphereEXT sphere{};
      sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
      sphere.position = {g.centre[0], g.centre[1], g.centre[2]};
      sphere.radius = g.radius;
      sphere.volumetricRadianceScale = 1;
      remixapi_LightInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.pNext = &sphere;
      info.hash = 0x464c4f5700000000ull + i; // "FLOW"
      info.radiance = {g.radiance[0], g.radiance[1], g.radiance[2]};
      info.isDynamic = 1;
      try {
        if (!state.lights[i])
          m_raster.createLight(info, state.lights[i]);
        else
          m_raster.updateLight(state.lights[i], info);
        m_raster.drawLight(state.lights[i]);
      } catch (...) {
        state.lights[i] = 0;
      }
    }
    state.lights.resize(glows.size());
    m_raster.setFlowRender(std::move(render));
  }
} // namespace remix
