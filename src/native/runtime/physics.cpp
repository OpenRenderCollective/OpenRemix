// Physics effects (remix_physics_ext.h): each Present, before the frame's
// snapshot, the registry's explosions step NVIDIA Flow's simulation; the
// volume it read back and a sphere light for each of its fires go into the
// frame (NativeResources::flowRender, the API scene's lights).
#include "runtime/flow_targets.h"
#include "runtime/runtime.h"
#include "scene/physics.h"
#if REMIX_HAS_FLOW
#include "physics/flow_scene.h"
#include "physics/flow_simulation.h"
#include "physics/flow_volume.h"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace remix {
  namespace {
#if REMIX_HAS_FLOW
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
      float position[3] = {};
      physics::FlowTriangles triangles;
      float ground = -1;
    };
    GatheredSite gatherSite(const NativeResources &resources, BoundsCache &cache, uint64_t handle,
                            const float position[3], float r, uint32_t upAxis, bool drawsToo) {
      GatheredSite site;
      site.handle = handle;
      std::copy(position, position + 3, site.position);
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
        if (!drawsToo || !d.traced() || d.viewModel || d.blend.enabled || d.bones || d.decal)
          continue;
        crop(d.surface, d.model.data(), d.firstIndex, d.indexCount, d.vertexOffset);
      }
      float down[3] = {};
      down[upAxis] = -1;
      site.ground = physics::castRay(site.triangles, position, down, 1.5f * r);
      return site;
    }

    // The scene around what a simulation shows now: each site gathered as it
    // starts, dropped as it ends.
    struct SiteRequest {
      uint64_t handle = 0;
      float position[3] = {};
      float radius = 1;
      bool flame = false; // may move, and what burns must not stop its own flames
    };
    struct SiteSet {
      std::vector<GatheredSite> sites;
      physics::FlowTriangles collision;
      uint64_t version = 0;
      void update(const std::vector<SiteRequest> &wanted, const NativeResources &resources, BoundsCache &cache,
                  uint32_t upAxis) {
        const size_t before = sites.size();
        std::erase_if(sites, [&](const GatheredSite &site) {
          return std::none_of(wanted.begin(), wanted.end(), [&](const SiteRequest &w) {
            if (w.handle != site.handle)
              return false;
            float d2 = 0;
            for (int k = 0; k < 3; ++k)
              d2 += (w.position[k] - site.position[k]) * (w.position[k] - site.position[k]);
            return !w.flame || d2 < w.radius * w.radius; // a fire that moved away is gathered again
          });
        });
        bool changed = sites.size() != before;
        for (const auto &w : wanted) {
          if (std::any_of(sites.begin(), sites.end(), [&](const GatheredSite &s) { return s.handle == w.handle; }))
            continue;
          if (sites.empty())
            cache.prune();
          sites.push_back(gatherSite(resources, cache, w.handle, w.position, w.radius, upAxis,
                                     !w.flame || !resources.staticDrawn()));
          changed = true;
          if (const char *v = std::getenv("REMIX_FLOW_PROFILE"); v && *v == '1')
            std::fprintf(
                stderr,
                "[remix] flow site %llx: %zu triangles, ground %.3g (radius %.3g, up %u, static %d, %zu draws)\n",
                (unsigned long long)w.handle, sites.back().triangles.count(), sites.back().ground, w.radius, upAxis,
                int(resources.staticDrawn()), resources.draws().size());
        }
        if (!changed)
          return;
        collision.positions.clear();
        for (const auto &site : sites)
          collision.positions.insert(collision.positions.end(), site.triangles.positions.begin(),
                                     site.triangles.positions.end());
        ++version;
      }
      physics::FlowScene scene(bool collide) const {
        physics::FlowScene out;
        if (collide) {
          out.collision = &collision;
          out.collisionVersion = version;
        }
        for (const auto &site : sites)
          out.sites.push_back({site.handle, site.ground});
        return out;
      }
    };

    // Flow's steps are recorded and submitted here, beside the frame: they are
    // on its own Vulkan device, and nobody waits for them but the next ones.
    class StepThread {
    public:
      ~StepThread() {
        {
          std::lock_guard guard(m_lock);
          m_stop = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable())
          m_thread.join();
      }
      // Until what was given is done. What the steps use is the caller's again.
      void wait() {
        std::unique_lock guard(m_lock);
        m_done.wait(guard, [&] { return !m_work; });
      }
      // After wait().
      void run(std::function<void()> work) {
        {
          std::lock_guard guard(m_lock);
          m_work = std::move(work);
          if (!m_thread.joinable())
            m_thread = std::thread([this] { loop(); });
        }
        m_wake.notify_all();
      }

    private:
      void loop() {
        std::unique_lock guard(m_lock);
        for (;;) {
          m_wake.wait(guard, [&] { return m_stop || m_work; });
          if (!m_work)
            return;
          guard.unlock();
          m_work(); // (nobody replaces it before it is done)
          guard.lock();
          m_work = {};
          m_done.notify_all();
        }
      }
      std::mutex m_lock;
      std::condition_variable m_wake, m_done;
      std::function<void()> m_work;
      bool m_stop = false;
      std::thread m_thread;
    };
#endif
  } // namespace

  struct RemixNativeRuntime::PhysicsRuntime {
#if REMIX_HAS_FLOW
    std::unique_ptr<FlowTargets> targets, fireTargets; // outlive the simulations below
    std::unique_ptr<physics::FlowSimulation> simulation, fires; // explosions; steady flames
    std::vector<scene::FlowRender::Blast> blasts;               // the last few
    uint64_t blastSerial = 0;
    struct Started {
      std::unique_ptr<physics::FlowSimulation> simulation;
      std::string error;
    };
    std::future<Started> starting, firesStarting; // those being made ready
#endif
    bool failed = false, firesFailed = false;
    bool computeQueue = false; // the simulations' (PhysicsSettings::computeQueue)
    std::vector<scene::Splatter> splatters; // the last hits
    std::vector<remixapi_LightHandle> lights; // runtime-owned, by slot
#if REMIX_HAS_FLOW
    BoundsCache bounds;
#endif
#if REMIX_HAS_FLOW
    SiteSet sites, fireSites;
    // The two simulations' volumes last shown, and a count of their changes.
    std::array<std::shared_ptr<const scene::FlowVolume>, 2> volumes;
    uint64_t version = 0;
    StepThread steps; // last: it ends before what it steps
#endif
  };

  void RemixNativeRuntime::PhysicsDeleter::operator()(PhysicsRuntime *physics) const { delete physics; }

  namespace {
    // Radiance of a sphere of radius `meters` that sends out `power` (a
    // volume's emission integrated over it, per steradian): its flux
    // 4 pi^2 r^2 L matches the volume's 4 pi P.
    float sphereRadiance(float power, float meters) { return power / (3.14159265f * std::max(meters * meters, 1e-6f)); }

  } // namespace

  void RemixNativeRuntime::destroyPhysics() {
    if (!m_physics)
      return;
    for (auto handle : m_physics->lights)
      if (handle)
        m_raster.destroyLight(handle);
    m_raster.setFlowRender({}); // (it holds the volumes, and they the targets)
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
#if REMIX_HAS_FLOW
    state.steps.wait(); // the last frame's (long done, or the game is that fast)
#endif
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
    scene::PhysicsRegistry::PublishSettings publish;
    publish.enabled = p.flowEnabled && !state.failed;
    publish.seconds = seconds;
    publish.maxExplosions = p.maxExplosions;
    publish.maxSources = p.maxSources;
    publish.linger = p.linger;
    publish.metersPerUnit = settings.trace.sceneScale;
    publish.upAxis = upAxis;
#if !REMIX_HAS_FLOW
    publish.enabled = false;
#endif
    const auto frame = registry.publish(publish);

    scene::FlowRender render;
    render.temperatureMax = p.temperatureMax;
    render.smokeDensity = p.smokeDensity;
    std::copy(std::begin(p.smokeColor), std::end(p.smokeColor), render.smokeColor);
    render.marchSteps = p.marchSteps;
    auto blast = [&](const float (&position)[3], float radius, float strength) {
      state.blasts.push_back({++state.blastSerial, {position[0], position[1], position[2]}, radius, strength});
    };
    for (const auto &e : frame.explosions)
      if (e.started)
        blast(e.position, e.radius * .45f, 6 * std::sqrt(std::max(e.energy, 0.f)));
    for (const auto &splash : frame.splashes)
      blast(splash.position, splash.radius, 2.2f * splash.density);
    if (state.blasts.size() > 32)
      state.blasts.erase(state.blasts.begin(), state.blasts.end() - 32);
    render.blasts = state.blasts;
    if (!frame.splatters.empty()) {
      // (The published frame has no meshes to look the static set's up in.)
      const auto still = scene::bloodScene(m_raster);
      for (auto splatter : frame.splatters) {
        splatter.scene = still;
        state.splatters.push_back(std::move(splatter));
      }
    }
    if (state.splatters.size() > 256)
      state.splatters.erase(state.splatters.begin(), state.splatters.end() - 256);
    render.splatters = state.splatters;
    scene::FlowEmission emission;
    emission.temperatureMax = p.temperatureMax;
    emission.ignition = p.ignition;
    emission.kelvinMin = p.kelvinMin;
    emission.kelvinMax = p.kelvinMax;
    emission.scale = p.emissionScale;
    render.emission = scene::flowEmissionTable(emission);

    uint32_t flags = 0;
#if REMIX_HAS_FLOW
    // A simulation takes a third of a second to start (its device, memory and
    // pipelines): on a thread of its own as soon as a host asks for physics
    // effects, so that the first explosion does not wait. One that comes
    // sooner does.
    using Started = PhysicsRuntime::Started;
    auto begin = [&](std::future<Started> &starting, uint32_t maxBlocks, float cellSize) {
      std::array<uint8_t, 16> uuid{};
      if (m_physicalDevice) {
        VkPhysicalDeviceIDProperties id{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
        std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID), uuid.begin());
      }
      physics::FlowSettings warm;
      warm.maxBlocks = maxBlocks;
      warm.cellSize = cellSize;
      starting = std::async(std::launch::async, [uuid, warm, queue = p.computeQueue] {
        uint8_t id[16];
        std::copy(uuid.begin(), uuid.end(), id);
        Started started;
        started.simulation = physics::FlowSimulation::create(id, queue, started.error);
        if (started.simulation)
          started.simulation->warm(warm);
        return started;
      });
    };
    auto start = [&](std::unique_ptr<physics::FlowSimulation> &simulation, std::future<Started> &starting, bool &failed,
                     bool needed, uint32_t maxBlocks, float cellSize, const char *what) {
      if (simulation || failed)
        return;
      if (!starting.valid()) {
        if (!needed && !(p.warmStart && traced && registry.asked()))
          return;
        begin(starting, maxBlocks, cellSize);
      }
      if (!needed && starting.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
      Started started = starting.get();
      simulation = std::move(started.simulation);
      if (!simulation) {
        failed = true;
        std::fprintf(stderr, "[remix] Flow %s are off: %s\n", what, started.error.c_str());
      }
    };
    const auto flames = frame.flameFrame();
    if (state.computeQueue != p.computeQueue) { // they start again on the other queue
      state.computeQueue = p.computeQueue;
      state.starting = {}, state.firesStarting = {};
      state.simulation.reset(), state.fires.reset();
    }
    if (publish.enabled) {
      start(state.simulation, state.starting, state.failed, !frame.empty(), p.maxBlocks, p.cellSize, "explosions");
      if (p.fire.enabled)
        start(state.fires, state.firesStarting, state.firesFailed, !flames.empty(), p.fire.maxBlocks, p.fire.cellSize,
              "fires");
    }
    if (!p.fire.enabled)
      state.fires.reset(); // its memory with it
    if (state.simulation || state.fires) {
      // Flow writes its smoke where the tracer reads it.
      // (Each simulation has buffers of its own: they differ in size.)
      auto shared = [&](std::unique_ptr<FlowTargets> &buffers, bool used) -> physics::FlowTargetSource {
        if (!buffers && used && m_flowSharing && p.sharedMemory)
          buffers = std::make_unique<FlowTargets>(m_physicalDevice, m_device);
        if (!buffers || buffers->failed())
          return {};
        if (!used || !p.sharedMemory) {
          buffers->trim();
          return {};
        }
        return [&buffers](uint64_t bytes) { return buffers->acquire(bytes); };
      };
      const float metersPerUnitFlow = std::max(settings.trace.sceneScale, 1e-6f);
      physics::FlowSettings flow;
      flow.cellSize = p.cellSize;
      flow.maxBlocks = p.maxBlocks;
      // Fewer steps for what is old, far or out of sight.
      std::array<float, 3> eye{};
      const float *clip = nullptr;
      if (m_raster.cameraValid()) {
        const auto world = scene::inverse(m_raster.view(REMIXAPI_CAMERA_TYPE_WORLD));
        eye = {world[12], world[13], world[14]};
        clip = &m_raster.camera(REMIXAPI_CAMERA_TYPE_WORLD)[0];
      }
      auto rate = [&](const scene::PhysicsFrame &of) {
        return physics::flowCalm(of, clip ? eye.data() : nullptr, clip, p.calmDistance)
                   ? std::min(p.stepsPerSecond, p.calmStepsPerSecond)
                   : p.stepsPerSecond;
      };
      flow.stepsPerSecond = rate(frame);
      flow.smokeFade = p.smokeFade;
      flow.coolingRate = p.coolingRate;
      flow.buoyancy = p.buoyancy;
      flow.vorticity = p.vorticity;
      flow.turbulence = p.turbulence;
      flow.fuelDarkening = p.fuelDarkening;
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
      flow.emission = emission;
      flow.smokeDensity = p.smokeDensity;
      {
        std::lock_guard lock(m_physicsSunLock);
        std::copy(std::begin(m_physicsSun), std::end(m_physicsSun), flow.toSun);
      }

      // Groups' sites are told apart by the top bit. A group's reach: what
      // its sources have covered, and at least a few metres (a smoke
      // grenade's cloud grows well past its first puffs).
      constexpr uint64_t groupSite = 1ull << 63;
      auto request = [&](const scene::SourceGroup &g, float least) {
        SiteRequest w;
        w.handle = g.id | groupSite;
        w.flame = g.flame;
        float extent = 0;
        for (int k = 0; k < 3; ++k) {
          w.position[k] = (g.min[k] + g.max[k]) * .5f;
          extent = std::max(extent, (g.max[k] - g.min[k]) * .5f);
        }
        w.radius = std::max(extent, least / metersPerUnitFlow);
        return w;
      };
      scene::PhysicsRegistry::SimulationReport report;
      auto count = [&](const scene::PhysicsRegistry::SimulationReport &r) {
        report.activeBlocks += r.activeBlocks;
        report.volumeBytes += r.volumeBytes;
        report.latencyFrames = std::max(report.latencyFrames, r.latencyFrames);
        report.milliseconds += r.milliseconds;
      };
      // Both simulations' boxes share the frame's.
      const bool both = state.simulation && state.fires && !frame.empty() && !flames.empty();
      flow.maxBoxes = both ? scene::flowVolumeSlots / 2 : scene::flowVolumeSlots;
      std::shared_ptr<const scene::FlowVolume> explosions, fires;
      std::function<void()> stepExplosions, stepFires; // with copies of all they need
      if (state.simulation) {
        std::vector<SiteRequest> wanted;
        for (const auto &e : frame.explosions)
          wanted.push_back({e.handle, {e.position[0], e.position[1], e.position[2]}, e.radius});
        for (const auto &g : frame.groups)
          if (!g.flame)
            wanted.push_back(request(g, 1.5f));
        state.sites.update(wanted, m_raster, state.bounds, frame.upAxis);
        if (!frame.empty())
          explosions = state.simulation->newest();
        count(state.simulation->report());
        stepExplosions = [simulation = state.simulation.get(), frame, flow, site = state.sites.scene(p.collision),
                          buffers = shared(state.targets, !frame.empty())] {
          simulation->step(frame, flow, site, buffers);
        };
      }
      if (state.fires) {
        auto fire = flow;
        fire.cellSize = p.fire.cellSize;
        fire.stepsPerSecond = rate(flames);
        fire.maxBlocks = p.fire.maxBlocks;
        fire.coolingRate = p.fire.coolingRate;
        fire.buoyancy = p.fire.buoyancy;
        fire.vorticity = p.fire.vorticity;
        fire.turbulence = p.fire.turbulence;
        fire.fuelDarkening = p.fire.fuelDarkening;
        fire.turbulenceSize = .2f; // licks, not billows
        fire.turbulenceSmoke = .2f;
        fire.burnRate = p.fire.burnRate;
        fire.heatPerBurn = p.fire.heatPerBurn;
        fire.smokePerBurn = p.fire.smokePerBurn;
        fire.smokeFade = p.fire.smokeFade;
        fire.dustWeight = 0; // hot smoke: nothing in it settles
        fire.flameHeat = p.fire.heat;
        fire.flameFuel = p.fire.fuel;
        fire.flameScale = p.fire.sourceScale;
        fire.flameFlicker = p.fire.flicker;
        fire.temperatureScale = p.fire.glow;
        fire.temperatureContrast = p.fire.contrast;
        std::vector<SiteRequest> wanted;
        for (const auto &g : flames.groups)
          wanted.push_back(request(g, .75f));
        state.fireSites.update(wanted, m_raster, state.bounds, frame.upAxis);
        if (!flames.empty())
          fires = state.fires->newest();
        count(state.fires->report());
        stepFires = [simulation = state.fires.get(), flames, fire, site = state.fireSites.scene(p.collision),
                     buffers = shared(state.fireTargets, !flames.empty())] {
          simulation->step(flames, fire, site, buffers);
        };
      }
      if (stepExplosions || stepFires)
        state.steps.run([stepExplosions = std::move(stepExplosions), stepFires = std::move(stepFires)] {
          if (stepExplosions)
            stepExplosions();
          if (stepFires)
            stepFires();
        });
      std::array volumes = {explosions, fires};
      if (volumes != state.volumes) {
        state.volumes = std::move(volumes);
        ++state.version;
      }
      render.volumes = state.volumes;
      render.version = state.version;
      registry.report(report);
    }
    if (p.flowEnabled && !state.failed)
      flags |= REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT;
    if ((flags & REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT) && p.fire.enabled && !state.firesFailed)
      flags |= REMIXAPI_PHYSICS_FLAME_SOURCES_EXT;
#endif
    if (flags && traced)
      flags |= REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT;
    if (traced && settings.trace.waterWaves)
      flags |= REMIXAPI_PHYSICS_WATER_SPLASHES_EXT;
    if (traced && settings.trace.blood)
      flags |= REMIXAPI_PHYSICS_SPLATTERS_EXT | REMIXAPI_PHYSICS_SPLATTER_CANVASES_EXT;
    registry.setCapabilities(flags, p.maxExplosions);

    // The fires' light: a sphere light at each box's glow, or, before the
    // first volume has come back, at each new explosion (its expected flash).
    struct Glow {
      float centre[3], radius, radiance[3];
      float clearance = 0; // nothing nearer shadows it
    };
    std::vector<Glow> glows;
    const float metersPerUnit = std::max(settings.trace.sceneScale, 1e-6f);
    const bool anyLight =
        frame.flamesVisible ||
        std::any_of(frame.explosions.begin(), frame.explosions.end(),
                    [](const scene::Explosion &e) { return !(e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT); }) ||
        std::any_of(frame.sources.begin(), frame.sources.end(),
                    [](const scene::VolumeSource &v) { return v.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT; });
    if (anyLight && p.lightScale > 0) {
      for (const auto &volume : render.volumes)
        for (size_t i = 0; volume && i < volume->glows.size(); ++i) {
          const auto &g = volume->glows[i];
          if (g.power[0] + g.power[1] + g.power[2] <= 0)
            continue;
          // A sphere within the fire's spread: its light leaves from where most of it burns.
          const float radius = std::max(g.radius * .6f, p.cellSize / metersPerUnit);
          Glow glow{{g.centre[0], g.centre[1], g.centre[2]}, radius, {}};
          for (int c = 0; c < 3; ++c)
            glow.radiance[c] = sphereRadiance(g.power[c], radius * metersPerUnit) * p.lightScale;
          // A fire burns around what burns: its centre may be inside the
          // prop, which must not hide the light of the flames outside it.
          if (volume == render.volumes[1])
            glow.clearance = std::max(g.radius * 1.5f, radius);
          glows.push_back(glow);
        }
      for (const auto &e : frame.explosions) {
        if ((e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT) || e.age > .12)
          continue;
        bool covered = false;
        if (const auto &volume = render.volumes[0])
          for (const auto &b : volume->boxes)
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
      // Into fog, where there is any. Not into the cells that light the smoke
      // otherwise: it has its fire's light already (flow_volume.glsl), and the
      // cells' average would keep it glowing seconds after the fire.
      sphere.volumetricRadianceScale = settings.trace.volumetrics ? 1.f : 0.f;
      remixapi_LightInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.pNext = &sphere;
      remixapi_LightInfoShadowClearanceEXT clearance{};
      clearance.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SHADOW_CLEARANCE_EXT;
      clearance.distance = g.clearance;
      if (g.clearance > 0)
        sphere.pNext = &clearance;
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
