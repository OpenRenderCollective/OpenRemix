#include "physics/flow_simulation.h"
#include "physics/flow_movers.h"
#include <NvFlowBrickVolume.h>
#include <NvFlowExt.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace remix::physics {
  namespace {
    void flowLog(NvFlowLogLevel level, const char *format, ...) {
      if (level == eNvFlowLogLevel_info)
        return; // Flow reports every allocation as info.
      va_list args;
      va_start(args, format);
      std::fprintf(stderr, "[remix] Flow %s: ", level == eNvFlowLogLevel_error ? "error" : "warning");
      std::vfprintf(stderr, format, args);
      std::fprintf(stderr, "\n");
      va_end(args);
    }
    // Flow is tuned in centimetres (its defaults are Omniverse's): world
    // units to the simulation's.
    constexpr float unitsPerMeter = 100;
    // A grid starts with this part of its most blocks, and grows and shrinks
    // with the smoke; memory no step used lately is let go after a few steps.
    constexpr uint32_t startShare = 3;
    constexpr int keptSteps = 3;
    constexpr uint64_t emitterLuid = 1ull << 40;
    // The frame's volume sources, by their place in the frame's list.
    constexpr uint64_t sourceLuid = 1ull << 56;
    constexpr uint64_t pushLuid = 1ull << 57;
    constexpr uint64_t trailLuid = 1ull << 58;
    constexpr uint64_t burstLuid = 1ull << 59;

    // The round sources of a new blast, broken up: each a smaller ball with
    // puffs about its edge that go their own ways. The puffs are at places of
    // the world, not of the source (sources have no identity from frame to
    // frame, and a blast's lie over one another): the same ones each step.
    void breakUp(std::vector<NvFlowEmitterSphereParams> &spheres, float cell, float amount) {
      constexpr size_t most = 384;
      const size_t count = spheres.size();
      size_t made = 0;
      for (size_t i = 0; i < count; ++i) {
        const auto ball = spheres[i]; // (the list grows)
        if (!ball.enabled || ball.radius < cell * 3 || (ball.coupleRateSmoke <= 0 && ball.coupleRateFuel <= 0))
          continue;
        // The places' distance: half to a whole radius, the same for sizes alike.
        float apart = cell * 2;
        while (apart * 2 <= ball.radius)
          apart *= 2;
        const float at[3] = {ball.position.x, ball.position.y, ball.position.z};
        int low[3], high[3];
        for (int k = 0; k < 3; ++k) {
          low[k] = int(std::floor((at[k] - ball.radius) / apart)) - 1;
          high[k] = int(std::floor((at[k] + ball.radius) / apart)) + 1;
        }
        const size_t before = made;
        for (int z = low[2]; z <= high[2]; ++z)
          for (int y = low[1]; y <= high[1]; ++y)
            for (int x = low[0]; x <= high[0] && made < most; ++x) {
              uint32_t h = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(z) * 83492791u;
              auto random = [&] {
                h ^= h >> 16, h *= 0x7feb352du, h ^= h >> 15, h *= 0x846ca68bu, h ^= h >> 16, h += 0x9e3779b9u;
                return float(h >> 8) * (1.f / 16777216.f);
              };
              const float place[3] = {(float(x) + random()) * apart, (float(y) + random()) * apart,
                                      (float(z) + random()) * apart};
              const float size = random(), pace = random(), there = random();
              float away[3], distance = 0;
              for (int k = 0; k < 3; ++k)
                away[k] = place[k] - at[k], distance += away[k] * away[k];
              distance = std::sqrt(distance);
              if (there > .8f || distance > ball.radius * .95f || distance < ball.radius * .45f)
                continue;
              auto puff = ball;
              puff.luid = burstLuid + made++;
              puff.position = {place[0], place[1], place[2]};
              puff.radius = std::max(apart * (.25f + .35f * size), cell * 1.5f);
              const float speed = amount * pace * pace * 4 * unitsPerMeter;
              puff.velocity.x += away[0] / distance * speed;
              puff.velocity.y += away[1] / distance * speed;
              puff.velocity.z += away[2] / distance * speed;
              puff.coupleRateVelocity = std::max(ball.coupleRateVelocity, 6.f);
              puff.divergence = 0, puff.coupleRateDivergence = 0;
              spheres.push_back(puff);
            }
        if (made > before)
          spheres[i].radius *= .85f;
      }
    }
  } // namespace

  // REMIX_FLOW_PROFILE=1: Flow's own GPU times by pass, which the renderer's
  // timers do not see (another device), to flow-<n>.txt in the settings
  // folder (REMIX_CONFIG_DIR) every 60 steps.
  struct GpuProfile {
    std::map<std::string, std::pair<double, uint32_t>> passes; // seconds, dispatches
    uint32_t steps = 0;
    size_t emitters = 0, blocks = 0;
    uint64_t bytes = 0; // the device memory Flow holds
    // Steps whose bricks had a buffer of the renderer's, and that Flow wrote there.
    uint32_t offered = 0, shared = 0;
    double cpu = 0; // milliseconds of the caller's thread
    std::FILE *record = nullptr;
    ~GpuProfile() {
      if (record)
        std::fclose(record);
    }
    int number = 0;
    static void take(void *user, NvFlowUint64, NvFlowUint count, NvFlowProfilerEntry *entries) {
      auto &p = *static_cast<GpuProfile *>(user);
      for (NvFlowUint i = 0; i < count; ++i) {
        auto &pass = p.passes[entries[i].label];
        pass.first += entries[i].gpuDeltaTime, ++pass.second;
      }
      if (++p.steps < 60)
        return;
      const char *folder = std::getenv("REMIX_CONFIG_DIR");
      const std::string path =
          (folder ? std::string(folder) + "/" : std::string()) + "flow-" + std::to_string(p.number) + ".txt";
      double total = 0;
      for (const auto &[label, pass] : p.passes)
        total += pass.first;
      if (std::FILE *f = std::fopen(path.c_str(), "w")) {
        std::fprintf(f,
                     "%.3f ms a step, %.1f emitters, %.0f blocks, %.0f MB, %u offered %u shared, cpu %.3f ms a step "
                     "(its thread)\n",
                     total * 1000 / p.steps, double(p.emitters) / p.steps, double(p.blocks) / p.steps,
                     double(p.bytes) / 1048576., p.offered, p.shared, p.cpu / p.steps);
        for (const auto &[label, pass] : p.passes)
          std::fprintf(f, "%8.4f ms %6.1f x %s\n", pass.first * 1000 / p.steps, double(pass.second) / p.steps,
                       label.c_str());
        std::fclose(f);
      }
      p.passes.clear();
      p.steps = 0, p.emitters = p.blocks = 0, p.offered = p.shared = 0, p.cpu = 0;
    }
  };

  struct FlowSimulation::State {
    GpuProfile gpu;
    NvFlowDeviceInterface *device = nullptr;
    NvFlowGridInterface *grid = nullptr;
    NvFlowDeviceManager *manager = nullptr;
    NvFlowDevice *flowDevice = nullptr;
    NvFlowDeviceQueue *queue = nullptr;
    NvFlowContext *context = nullptr;
    NvFlowContextInterface contextInterface{};
    NvFlowGrid *flowGrid = nullptr;
    uint32_t maxLocations = 0;
    uint64_t room = 0;          // bricks a target has room for
    std::vector<uint64_t> held; // the targets Flow has the memory of
    int draining = 0;           // empty steps left, which let the memory of what is over go
    double time = 0;
    double clock = 0;     // FlowSettings' at the last step
    double clearedAt = 0; // when the grid last was
    // Where each fire's flames were at the last step, by its group: a frame may
    // pass without one, and a thrown fire burns all along the way since.
    struct Place {
      std::array<float, 3> at{};
      double time = 0;
    };
    std::unordered_map<uint64_t, Place> places;
    FlowWakes wakes; // through the vapour
    // A grid begun anew in the middle of a fire (its cells changed size): so
    // many steps to catch up, thrice as fast, while the fire of before is shown.
    double catchUp = 0;
    uint64_t shownFrom = 0; // the first of its readbacks that is
    uint64_t version = 0, flushed = 0, decoded = 0;
    bool idle = true;
    uint32_t unseen = 0; // steps since the grid began with no volume of it yet
    // The collision mesh in Flow's units, uploaded when its version changes.
    std::vector<NvFlowFloat3> collisionPositions;
    std::vector<int> collisionIndices, collisionCounts;
    uint64_t collisionVersion = 0, collisionUpload = 0;

    // One step of an empty grid of the first size.
    void drain() {
      NvFlowGridDesc desc = NvFlowGridDesc_default;
      desc.maxLocations = std::max(maxLocations / startShare, 64u);
      desc.maxLocationsGrown = maxLocations;
      if (draining == keptSteps + 4)
        grid->resetGrid(context, flowGrid, &desc);
      --draining;
      NvFlowGridSimulateLayerParams layer = NvFlowGridSimulateLayerParams_default;
      layer.luid = 1;
      layer.densityCellSize = cellSize;
      layer.forceClear = NV_FLOW_TRUE;
      layer.brickExport.enabled = NV_FLOW_FALSE;
      NvFlowUint8 *layers[1] = {reinterpret_cast<NvFlowUint8 *>(&layer)};
      ++version;
      NvFlowDatabaseTypeSnapshot type = {version, &NvFlowGridSimulateLayerParams_NvFlowReflectDataType, layers, 1u};
      time += 1. / 60;
      NvFlowGridParamsDescSnapshot snapshot{};
      snapshot.snapshot = {version, &type, 1u};
      snapshot.absoluteSimTime = time;
      snapshot.deltaTime = 1.f / 60;
      snapshot.globalForceClear = NV_FLOW_TRUE;
      NvFlowGridParamsDesc params = {&snapshot, 1u};
      grid->simulate(context, flowGrid, &params, NV_FLOW_FALSE);
      NvFlowUint64 value = 0;
      device->flush(queue, &value, nullptr, nullptr);
      flushed = decoded = value;
      if (!draining)
        written.clear(); // (their steps are long done)
      held.clear();      // (with nothing to export Flow lets go of every target)
    }

    float cellSize = 0;
    // The readbacks become volumes on a thread of their own: Present only
    // copies the newest one in, and takes the last finished volume. A
    // readback that comes while one is being built waits for the next
    // (newer) one.
    struct Job {
      std::vector<uint32_t> records, bricks; // bricks: whole, where they came with none
      FlowTarget target;                     // or where they are
      float cellSize = 1;                    // world units
      FlowVolumeLimits limits;
      uint64_t generation = 0;
    };
    struct Builder {
      std::mutex lock;
      std::condition_variable wake;
      bool stop = false, queued = false, busy = false, ready = false;
      Job job;
      std::shared_ptr<const scene::FlowVolume> result;
      uint32_t resultBytes = 0;
      uint64_t resultGeneration = 0;
      std::thread thread;

      void run() {
        std::unique_lock guard(lock);
        for (;;) {
          wake.wait(guard, [&] { return stop || queued; });
          if (stop)
            return;
          Job work = std::move(job);
          queued = false;
          busy = true;
          guard.unlock();
          auto volume = std::make_shared<scene::FlowVolume>();
          if (!work.target.id)
            work.records = flowBrickRecords(work.bricks.data(), work.bricks.size(), work.limits.temperatureContrast,
                                            work.limits.emission.temperatureMax);
          const bool whole =
              buildFlowVolume(work.records.data(), work.records.size(), work.cellSize, work.limits, *volume);
          const uint32_t bytes = uint32_t(
              (volume->cells.size() + size_t(work.records.empty() ? 0 : work.records[0]) * NV_FLOW_BRICK_STRIDE_WORDS) *
              sizeof(uint32_t));
          volume->address = work.target.address;
          volume->owner = std::move(work.target.owner);
          if (!work.target.id)
            volume->bricks = std::move(work.bricks);
          work.target = {};
          if (volume->boxes.empty())
            volume.reset();
          guard.lock();
          job.records.swap(work.records); // its memory, for the next
          busy = false;
          if (!whole)
            continue; // the volume before it stays
          ready = true;
          result = std::move(volume);
          resultBytes = bytes;
          resultGeneration = work.generation;
        }
      }
    };
    Builder builder;
    // The buffers of steps not yet seen to be done, oldest first.
    std::deque<FlowTarget> written;
    uint32_t bricks = 0;     // the most a step held lately
    uint64_t generation = 1; // changes when the grid is cleared: older results are dropped

    State() {
      builder.thread = std::thread([this] { builder.run(); });
    }
    ~State() {
      {
        std::lock_guard guard(builder.lock);
        builder.stop = true;
      }
      builder.wake.notify_all();
      if (builder.thread.joinable())
        builder.thread.join();
      if (queue)
        device->waitIdle(queue);
      if (flowGrid)
        grid->destroyGrid(context, flowGrid);
      if (queue)
        device->waitIdle(queue);
      if (flowDevice)
        device->destroyDevice(manager, flowDevice);
      if (manager)
        device->destroyDeviceManager(manager);
    }
  };

  FlowSimulation::FlowSimulation(std::unique_ptr<State> state) : m_state(std::move(state)) {}
  FlowSimulation::~FlowSimulation() = default;

  std::unique_ptr<FlowSimulation> FlowSimulation::create(const uint8_t (&deviceUuid)[16], bool computeQueue,
                                                         std::string &error) {
    auto state = std::make_unique<State>();
    state->device = NvFlowGetDeviceInterface(eNvFlowContextApi_vulkan);
    state->grid = NvFlowGetGridInterface();
    if (!state->device || !state->grid) {
      error = "Flow's Vulkan interface is missing";
      return nullptr;
    }
    state->manager = state->device->createDeviceManager(NV_FLOW_FALSE, nullptr, 0u);
    if (!state->manager) {
      error = "Flow could not load Vulkan";
      return nullptr;
    }
    // The renderer's GPU: Flow's copy then travels no further than system memory.
    const bool any = std::all_of(std::begin(deviceUuid), std::end(deviceUuid), [](uint8_t b) { return b == 0; });
    NvFlowPhysicalDeviceDesc physical{};
    uint32_t chosen = UINT32_MAX;
    for (NvFlowUint i = 0; state->device->enumerateDevices(state->manager, i, &physical); ++i)
      if (any || std::memcmp(physical.deviceUUID, deviceUuid, 16) == 0) {
        chosen = i;
        break;
      }
    if (chosen == UINT32_MAX) {
      error = "Flow found no Vulkan device matching the renderer's";
      return nullptr;
    }
    NvFlowDeviceDesc desc{};
    desc.deviceIndex = chosen;
    desc.enableExternalUsage = NV_FLOW_TRUE; // (FlowTarget)
    desc.logPrint = flowLog;
    desc.computeQueue = computeQueue;
    state->flowDevice = state->device->createDevice(state->manager, &desc);
    if (!state->flowDevice) {
      error = "Flow could not create its Vulkan device";
      return nullptr;
    }
    state->queue = state->device->getDeviceQueue(state->flowDevice);
    NvFlowContextInterface_duplicate(&state->contextInterface, state->device->getContextInterface(state->queue));
    state->context = state->device->getContext(state->queue);
    return std::unique_ptr<FlowSimulation>(new FlowSimulation(std::move(state)));
  }

  void FlowSimulation::warm(const FlowSettings &settings) {
    scene::PhysicsFrame frame;
    frame.enabled = true;
    frame.seconds = 1. / 60;
    frame.metersPerUnit = 1;
    frame.sourcesVisible = true;
    scene::VolumeSource source;
    source.flags = REMIXAPI_VOLUME_SOURCE_SMOKE_EXT;
    source.radius = source.density = .2f;
    frame.sources.push_back(source);
    FlowTriangles triangle;
    triangle.positions = {0, 0, 0, .1f, 0, 0, 0, .1f, 0};
    FlowScene scene;
    scene.collision = &triangle;
    scene.collisionVersion = ~0ull;
    // The passes are not all met in the first step (nothing to advect yet).
    for (int i = 0; i < 6; ++i) {
      step(frame, settings, scene);
      m_state->device->waitIdle(m_state->queue);
    }
    frame.sources.clear();
    frame.sourcesVisible = false;
    step(frame, settings, {}); // idle: cleared when the first effect comes
  }

  std::shared_ptr<const scene::FlowVolume> FlowSimulation::newest() {
    auto &s = *m_state;
    std::lock_guard guard(s.builder.lock);
    if (s.builder.ready) {
      s.builder.ready = false;
      if (s.builder.resultGeneration == s.generation) {
        m_volume = std::move(s.builder.result);
        m_report.volumeBytes = s.builder.resultBytes;
      }
      s.builder.result.reset();
    }
    return m_volume;
  }

  std::shared_ptr<const scene::FlowVolume> FlowSimulation::step(const scene::PhysicsFrame &frame,
                                                                const FlowSettings &settings, const FlowScene &scene,
                                                                const FlowTargetSource &targets) {
    auto &s = *m_state;
    // REMIX_FLOW_PROFILE=1: the step's CPU phases, every 60 steps.
    static const bool profile = [] {
      const char *v = std::getenv("REMIX_FLOW_PROFILE");
      return v && *v == '1';
    }();
    const auto begin = std::chrono::steady_clock::now();
    if (frame.empty() || !frame.enabled) {
      // Nothing left to show: the grid is cleared when the next explosion comes.
      if (!s.idle) {
        ++s.generation;
        s.draining = keptSteps + 4;
      }
      s.idle = true;
      s.unseen = 0;
      if (s.draining && s.flowGrid)
        s.drain();
      m_volume.reset();
      m_report = {};
      return nullptr;
    }
    // Between steps there is nothing to do for the GPU: Flow would lay out,
    // light and copy the same grid again. The volume before may be ready.
    // (Flow is handed whole steps, and what is left over waits here.)
    const double stepSeconds = 1.0 / std::clamp(settings.stepsPerSecond, 15.f, 240.f);
    // Steps fall on the clock's own ticks, each simulation's a share of a step
    // apart from the others': a frame seldom has two of them to pay for.
    const double clock = settings.clock >= 0 ? settings.clock : s.clock + std::clamp(frame.seconds, 0.0, .1);
    const auto ticks = [&](double at) { return std::floor(at / stepSeconds + settings.phase + 1e-3); };
    // (A shot opens the smoke in the frame it is met, whatever the pace.)
    const bool shot = std::any_of(scene.pushes.begin(), scene.pushes.end(), [](const FlowPush &p) { return p.once; });
    double steps = std::max(ticks(clock) - ticks(std::clamp(s.clock, clock - .1, clock)), s.idle || shot ? 1.0 : 0.0);
    if (steps < 1)
      return newest();
    s.clock = clock;
    if (s.catchUp > 0)
      steps = std::max(steps, 3.0);
    const uint32_t maxLocations = std::clamp(settings.maxBlocks, 64u, 65536u);
    if (!s.flowGrid || maxLocations != s.maxLocations) {
      NvFlowGridDesc gridDesc = NvFlowGridDesc_default;
      gridDesc.maxLocations = std::max(maxLocations / startShare, 64u);
      gridDesc.maxLocationsGrown = maxLocations;
      if (!s.flowGrid) {
        s.flowGrid =
            s.grid->createGrid(&s.contextInterface, s.context, NvFlowGetOpList(), NvFlowGetExtOpList(), &gridDesc);
        // (Two pools: the grid's own and the device's.)
        s.grid->setResourceMinLifetime(s.context, s.flowGrid, keptSteps);
        s.device->setResourceMinLifetime(s.context, keptSteps);
      } else {
        s.grid->resetGrid(s.context, s.flowGrid, &gridDesc);
      }
      s.maxLocations = maxLocations;
    }
    if (profile && s.version == 0)
      std::fprintf(stderr, "[remix] Flow grid in %.0f ms\n",
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    const float unitsPerWorld = frame.metersPerUnit * unitsPerMeter;
    float up[3] = {};
    up[std::min(frame.upAxis, 2u)] = 1;

    NvFlowGridSimulateLayerParams layer = NvFlowGridSimulateLayerParams_default;
    layer.luid = 1;
    layer.densityCellSize = std::max(settings.cellSize, .01f) * unitsPerMeter;
    // (Blocks are counted in cells: what was there would be elsewhere, so it goes.)
    const bool clear = s.idle || s.cellSize != layer.densityCellSize;
    if (clear)
      s.clearedAt = s.time;
    if (s.idle)
      s.catchUp = 0, s.shownFrom = 0;
    if (s.cellSize != layer.densityCellSize) {
      if (!s.idle && m_volume)
        s.catchUp = 15, s.shownFrom = UINT64_MAX;
      // Readbacks do not tell their cells' size: those of the old one are dropped.
      s.cellSize = layer.densityCellSize;
      s.decoded = s.flushed;
      ++s.generation;
    }
    layer.forceClear = clear ? NV_FLOW_TRUE : NV_FLOW_FALSE;
    layer.stepsPerSecond = std::clamp(settings.stepsPerSecond, 15.f, 240.f);
    // A slow frame catches up by at most a few steps (no spiral of ever longer frames).
    layer.maxStepsPerSimulate = 4;
    auto &advection = layer.advection;
    // A grid that fills up clears sooner: many explosions at once share it,
    // and the old ones' smoke makes room for the new (past the limit, Flow
    // lets go of the blocks that hold the least).
    s.wakes.step(steps * stepSeconds, frame.metersPerUnit);
    if (settings.marked)
      for (const auto &one : scene.pushes)
        if (!one.cut)
          s.wakes.add(one.position, one.velocity, one.radius);
    const float full = float(m_report.activeBlocks) / float(maxLocations);
    const float crowded = std::clamp((full - .55f) / .25f, 0.f, 1.f);
    advection.smoke.fade = std::max(settings.smokeFade, 0.f) + 1.75f * crowded * crowded;
    advection.coolingRate = std::max(settings.coolingRate, 0.f);
    advection.buoyancyPerTemp = settings.buoyancy;
    // Dust is heavier than air: it sinks, and spreads where the ground stops it.
    advection.buoyancyPerSmoke = -std::max(settings.dustWeight, 0.f);
    advection.buoyancyMaxSmoke = 1;
    advection.smokePerBurn = std::max(settings.smokePerBurn, 0.f);
    // A short fire: the fuel goes quickly, each burn adds a little heat.
    advection.fuelPerBurn = std::max(settings.burnRate, .01f);
    advection.tempPerBurn = std::max(settings.heatPerBurn, 0.f);
    // The blast's push dies down (the ground ring slows as it spreads).
    advection.velocity.damping = .25f;
    // Buoyancy pushes against gravity: along the scene's up axis.
    advection.gravity = {-up[0] * 100.f, -up[1] * 100.f, -up[2] * 100.f};
    // Smooth interpolation, and vorticity that favours no axis: what the
    // grid would print into the flow as stripes and flat faces.
    advection.cubicDensity = advection.cubicVelocity = NV_FLOW_TRUE;
    // Only the blocks the smoke is about to enter, not every block's six
    // neighbours: the same smoke in about a fifth fewer blocks.
    layer.summaryAllocate.neighborReach = .1f;
    layer.blockMinLifetime = 2;
    // A blast is thrown apart: what is new of it is stirred harder, in smaller
    // eddies. (It was smooth balls for the second its own turbulence took.)
    float fresh = 0;
    if (!settings.marked && settings.burst > 0) {
      double age = 10;
      for (const auto &e : frame.explosions)
        age = std::min(age, double(e.age));
      for (const auto &g : frame.groups)
        if (!g.flame && !g.vapour)
          age = std::min(age, g.age);
      fresh = settings.burst * float(std::clamp((.9 - age) / .6, 0., 1.));
    }
    auto &vorticity = layer.vorticity;
    vorticity.isotropic = NV_FLOW_TRUE;
    vorticity.forceScale = std::max(settings.vorticity, 0.f);
    vorticity.turbulenceForce = std::max(settings.turbulence, 0.f) * (1 + 3 * fresh) * unitsPerMeter;
    vorticity.turbulenceSize = std::max(settings.turbulenceSize * (1 - .4f * std::min(fresh, 1.f)), .01f) * unitsPerMeter;
    vorticity.turbulenceSmokeMask = std::max(settings.turbulenceSmoke, 0.f) * (1 + fresh);
    auto &exported = layer.brickExport;
    exported.enabled = NV_FLOW_TRUE;
    exported.smokeThreshold = .003f;
    exported.smokeExtinction = settings.smokeDensity / unitsPerMeter;
    exported.toSun = {settings.toSun[0], settings.toSun[1], settings.toSun[2]};
    exported.up = {up[0], up[1], up[2]};
    exported.fuelDarkening = settings.marked ? -1.f : std::max(settings.fuelDarkening, 0.f);
    if (settings.marked) {
      advection.burnPerTemp = 0;
      // (By a share a second, which keeps the mark's: `fade` takes as much from all.)
      // (What was thrown out of a plume has no source: it is given time to be seen.)
      advection.smoke.damping = flowFadeShare(settings.smokeFade * (1 - .65f * s.wakes.stirred()), crowded);
      advection.smoke.fade = .02f;
      advection.fuel = advection.smoke;
      advection.fuel.fade = 0;
      exported.temperatureThreshold = 1e6f;
    }
    exported.glowContrast = std::max(settings.temperatureContrast, .01f);
    exported.glowScale = settings.temperatureScale;
    exported.glowMaximum = settings.emission.temperatureMax;
    // The smoke's own shading is a twentieth of a second old at most (and new
    // where the smoke changed): half of what the export costs.
    exported.lightSteps = settings.stepsPerSecond > 45 ? 3 : 2;
    // The bricks stay on the GPU where the renderer has a buffer for them: room
    // for a third more than lately; the size holds until that is too few, or
    // three times too many.
    FlowTarget target;
    std::function<void(bool)> opened;
    if (targets) {
      const uint64_t needed = s.bricks + s.bricks / 5, most = uint64_t(maxLocations) * 16;
      if (s.room < std::min(needed, most) || s.room > std::max<uint64_t>(needed * 3, 4096))
        s.room =
            std::clamp<uint64_t>((s.bricks + s.bricks / 2 + 2047) / 2048 * 2048, 4096, std::max<uint64_t>(most, 4096));
      target = targets((NV_FLOW_BRICK_HEADER_WORDS + s.room * NV_FLOW_BRICK_STRIDE_WORDS) * sizeof(uint32_t));
      if (target.id) {
        exported.targetId = target.id;
        // (Flow lets go of those it has not written to for a while.)
        if (std::find(s.held.begin(), s.held.end(), target.id) == s.held.end())
          exported.targetHandle = target.open(opened);
        exported.targetBytes = target.bytes;
      }
    }

    // Each explosion: a fireball (fuel and heat, pushed out), a ring of dust
    // on the ground (cold, rolling outwards) and a column rising from the
    // middle. Times are the explosion's: the fireball emits for its
    // duration, the ring twice that, the column three times.
    std::vector<NvFlowEmitterSphereParams> spheres;
    spheres.reserve(frame.explosions.size() * 10);
    // Two directions across the up axis, for the ring.
    const int upAxis = int(std::min(frame.upAxis, 2u));
    const int side0 = (upAxis + 1) % 3, side1 = (upAxis + 2) % 3;
    constexpr int ringSources = 8;
    for (const auto &e : frame.explosions) {
      const float radius = e.radius * unitsPerWorld;
      const float position[3] = {e.position[0] * unitsPerWorld, e.position[1] * unitsPerWorld,
                                 e.position[2] * unitsPerWorld};
      const float duration = std::max(e.duration, .02f);
      const bool underwater = e.flags & REMIXAPI_EXPLOSION_UNDERWATER_EXT;
      // The game's sprites are its fire and column (volume sources).
      const bool sourced = e.flags & REMIXAPI_EXPLOSION_SOURCES_EXT;
      const float energy = std::min(e.energy, 3.f);
      // The ground, if it is within reach below: the explosion stands on it.
      const float groundWorld = scene.ground(e.handle);
      const bool grounded = groundWorld >= 0 && groundWorld * unitsPerWorld <= radius * 1.5f;
      float ground[3];
      for (int k = 0; k < 3; ++k)
        ground[k] = position[k] - up[k] * (grounded ? groundWorld * unitsPerWorld : 0.f);
      auto sphere = [&](uint64_t part) -> NvFlowEmitterSphereParams & {
        spheres.push_back(NvFlowEmitterSphereParams_default);
        auto &p = spheres.back();
        p.luid = emitterLuid + (e.handle << 4) + part;
        p.velocityIsWorldSpace = NV_FLOW_TRUE;
        p.allocationScale = 1;        // (room beyond it comes as the gas gets there: neighborReach)
        p.multisample = NV_FLOW_TRUE; // round, not the grid's steps
        p.velocity = {e.velocity[0] * unitsPerWorld, e.velocity[1] * unitsPerWorld, e.velocity[2] * unitsPerWorld};
        p.temperature = p.fuel = p.smoke = p.divergence = 0;
        p.coupleRateVelocity = p.coupleRateTemperature = p.coupleRateFuel = p.coupleRateSmoke = 0;
        p.coupleRateDivergence = 0;
        return p;
      };
      const float minimum = layer.densityCellSize * 2;
      if (!sourced) {
        // The fireball, a little above the ground.
        auto &p = sphere(0);
        p.enabled = e.age < duration ? NV_FLOW_TRUE : NV_FLOW_FALSE;
        for (int k = 0; k < 3; ++k)
          (&p.position.x)[k] = grounded ? ground[k] + up[k] * radius * .35f : position[k];
        p.radius = std::max(radius * std::max(settings.sourceScale, .05f), minimum);
        p.divergence = settings.expansion * energy * radius / duration * .05f;
        p.coupleRateDivergence = 10;
        p.temperature = (underwater ? .3f : 1.1f) * energy;
        p.fuel = (underwater ? 0.f : .8f) * energy;
        p.smoke = .3f * e.smoke;
        p.coupleRateVelocity = 4;
        p.coupleRateTemperature = 10;
        p.coupleRateFuel = 10;
        p.coupleRateSmoke = e.smoke > 0 ? 4.f : 0.f;
      }
      if (grounded && e.smoke > 0) {
        // The ring of dust: cold, heavy, thrown outwards along the ground.
        const float speed = settings.dustSpread * radius / .3f;
        for (int i = 0; i < ringSources; ++i) {
          const float angle = 6.2831853f * (float(i) + float(e.seed % 97) / 97.f) / ringSources;
          float out[3] = {};
          out[side0] = std::cos(angle), out[side1] = std::sin(angle);
          auto &p = sphere(1 + i);
          p.enabled = e.age < duration * 2 ? NV_FLOW_TRUE : NV_FLOW_FALSE;
          for (int k = 0; k < 3; ++k) {
            (&p.position.x)[k] =
                ground[k] + out[k] * radius * .3f + up[k] * std::max(layer.densityCellSize * 2.5f, radius * .12f);
            (&p.velocity.x)[k] += out[k] * speed + up[k] * speed * .08f;
          }
          p.radius = std::max(radius * .16f, minimum);
          p.smoke = 1.5f * e.smoke;
          p.coupleRateVelocity = 8;
          p.coupleRateSmoke = 6;
        }
      }
      if (e.smoke > 0 && !sourced) {
        // The column: warm dust and smoke carried up from the middle.
        auto &p = sphere(1 + ringSources);
        p.enabled = e.age < duration * 3 ? NV_FLOW_TRUE : NV_FLOW_FALSE;
        for (int k = 0; k < 3; ++k) {
          (&p.position.x)[k] = (grounded ? ground[k] : position[k]) + up[k] * radius * .25f;
          (&p.velocity.x)[k] += up[k] * settings.columnRise * radius / .25f;
        }
        p.radius = std::max(radius * .22f, minimum);
        p.smoke = 1.2f * e.smoke;
        p.temperature = underwater ? 0.f : .35f;
        p.coupleRateVelocity = 6;
        p.coupleRateSmoke = 5;
        p.coupleRateTemperature = 3;
      }
    }
    // The game's own fire and smoke (its sprites): each a sphere for this
    // frame, filling towards the sprite's heat and fuel or smoke. A sprite
    // shows a soft disc within its square: the sphere is a little smaller.
    // The velocity is held only where the source moves (a still sprite does
    // not stop the gas rising through it).
    const uint32_t sources = uint32_t(std::min<size_t>(frame.sources.size(), scene::maxSourcesLimit));
    std::unordered_map<uint64_t, std::array<float, 3>> ways; // world units, of each fire since the last step
    {
      std::unordered_map<uint64_t, std::array<float, 4>> sums;
      for (uint32_t i = 0; i < sources; ++i)
        if (const auto &src = frame.sources[i]; src.group && src.flags & REMIXAPI_VOLUME_SOURCE_FLAME_EXT) {
          auto &sum = sums[src.group];
          for (int k = 0; k < 3; ++k)
            sum[k] += src.position[k];
          ++sum[3];
        }
      std::unordered_map<uint64_t, State::Place> now;
      for (const auto &[group, sum] : sums) {
        State::Place place{{sum[0] / sum[3], sum[1] / sum[3], sum[2] / sum[3]}, s.time};
        if (const auto last = s.places.find(group); last != s.places.end() && s.time - last->second.time < .25)
          ways[group] = {place.at[0] - last->second.at[0], place.at[1] - last->second.at[1],
                         place.at[2] - last->second.at[2]};
        now[group] = place;
      }
      s.places.swap(now);
    }
    for (uint32_t i = 0; i < sources; ++i) {
      const auto &src = frame.sources[i];
      spheres.push_back(NvFlowEmitterSphereParams_default);
      auto &p = spheres.back();
      p.luid = sourceLuid + i;
      p.velocityIsWorldSpace = NV_FLOW_TRUE;
      p.allocationScale = 1;        // (room beyond it comes as the gas gets there: neighborReach)
      p.multisample = NV_FLOW_TRUE; // round, not the grid's steps
      for (int k = 0; k < 3; ++k) {
        (&p.position.x)[k] = src.position[k] * unitsPerWorld;
        (&p.velocity.x)[k] = src.velocity[k] * unitsPerWorld;
      }
      const float speed = std::sqrt(src.velocity[0] * src.velocity[0] + src.velocity[1] * src.velocity[1] +
                                    src.velocity[2] * src.velocity[2]) *
                          unitsPerWorld;
      p.radius = std::max(src.radius * unitsPerWorld * settings.spriteScale, layer.densityCellSize * 1.5f);
      p.temperature = p.fuel = p.smoke = p.divergence = 0;
      p.coupleRateVelocity = speed > layer.densityCellSize ? 4.f : 0.f;
      p.coupleRateTemperature = p.coupleRateFuel = p.coupleRateSmoke = p.coupleRateDivergence = 0;
      const float density = std::clamp(src.density, 0.f, 4.f);
      if (src.flags & REMIXAPI_VOLUME_SOURCE_FLAME_EXT) {
        // A steady flame's base: held at its heat and fuel; what rises from
        // it goes on burning.
        // Its time follows from where it is (sources have no identity from
        // frame to frame): two waves that seldom peak together.
        const float phase = p.position.x * .13f + p.position.y * .17f + p.position.z * .11f;
        const float wave = .5f + .25f * float(std::sin(s.time * 13 + phase) + std::sin(s.time * 21.7 + phase * 1.7));
        // A new fire catches at once, and flickers once it burns.
        const bool kindling = s.time - s.clearedAt < .4 ||
                              std::any_of(
                                  frame.groups.begin(), frame.groups.end(),
                                  [&](const scene::SourceGroup &g) { return g.id == src.group && g.age < .4; });
        const float flicker = kindling ? 0.f : std::clamp(settings.flameFlicker, 0.f, 1.f);
        const float strength = density * (1 - flicker * (1 - wave));
        p.radius = std::max(src.radius * unitsPerWorld * settings.flameScale, layer.densityCellSize * 1.5f);
        p.temperature = settings.flameHeat * std::min(strength, 1.f);
        p.fuel = settings.flameFuel * strength;
        // One that moves takes its gas along, and lights what it reaches at
        // once: it is soon somewhere else.
        const bool moving = speed > layer.densityCellSize;
        p.coupleRateVelocity = moving ? 20.f : 0.f;
        p.coupleRateTemperature = moving || kindling ? 40.f : 10.f;
        p.coupleRateFuel = moving || kindling ? 40.f : 10.f;
        // Thrown, it goes several times its size in a step: it burns all along
        // that way, not in a row of balls.
        if (moving) {
          float way[3], length = 0; // since the last step: as far as it went, else as its speed says
          const auto went = ways.find(src.group);
          for (int k = 0; k < 3; ++k) {
            way[k] = went != ways.end() ? went->second[k] * unitsPerWorld
                                        : (&p.velocity.x)[k] * float(steps * stepSeconds);
            length += way[k] * way[k];
          }
          length = std::sqrt(length);
          // (Farther than anything flies: it was put elsewhere.)
          if (length > 20 * unitsPerMeter)
            length = 0;
          // (Some for each of many: a blast's burning pieces are dozens.)
          const int more = std::clamp(int(length / std::max(p.radius * 1.2f, 1e-6f)), 0,
                                      std::clamp(int(96 / std::max(sources, 1u)), 1, 15));
          const auto at = p; // (p is gone once the list grows)
          for (int n = 1; n <= more; ++n) {
            auto between = at;
            const float back = float(n) / float(more + 1);
            between.luid = trailLuid + i * 16ull + n;
            between.position = {at.position.x - way[0] * back, at.position.y - way[1] * back,
                                at.position.z - way[2] * back};
            spheres.push_back(between);
          }
          continue;
        }
      }
      if (src.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT) {
        p.temperature = settings.spriteHeat * density;
        p.fuel = settings.spriteHeat * .6f * density;
        p.coupleRateTemperature = 8;
        p.coupleRateFuel = 8;
      }
      if (src.flags & REMIXAPI_VOLUME_SOURCE_SMOKE_EXT) {
        // Only the first of an explosion's smoke sprites: they hang on for
        // seconds, and held a ball of smoke where the blast had been while the
        // gas around it was long gone.
        double age = 0;
        for (const auto &g : frame.groups)
          if (g.id == src.group && src.group)
            age = g.age;
        const float fresh = float(std::clamp((.7 - age) / .35, 0., 1.));
        p.smoke = settings.spriteSmoke * density * fresh;
        p.coupleRateSmoke = 5 * fresh;
      }
      if (src.flags & REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT) {
        p.smoke = settings.vapourSmoke * density;
        p.temperature = settings.vapourHeat;
        p.fuel = settings.marked ? p.smoke * std::clamp(1 - src.shade, 0.f, 1.f) : 0.f;
        const float rate = 6 * s.wakes.left(src.position, src.radius * settings.spriteScale);
        p.coupleRateSmoke = p.coupleRateTemperature = rate;
        p.coupleRateFuel = settings.marked ? rate : 0.f;
        p.coupleRateVelocity = speed > layer.densityCellSize ? 10.f : 0.f;
      }
    }
    if (fresh > 0)
      breakUp(spheres, layer.densityCellSize, settings.burst);
    // What moves through the gas, or beside it (none of it makes room of its own).
    uint64_t pushed = 0;
    const auto push = [&](const FlowPush &from) {
      spheres.push_back(NvFlowEmitterSphereParams_default);
      auto &p = spheres.back();
      p.luid = pushLuid + pushed++;
      p.velocityIsWorldSpace = NV_FLOW_TRUE;
      p.allocationScale = 0;
      p.multisample = NV_FLOW_TRUE;
      for (int k = 0; k < 3; ++k) {
        (&p.position.x)[k] = from.position[k] * unitsPerWorld;
        (&p.velocity.x)[k] = from.velocity[k] * unitsPerWorld;
      }
      // Smoke does not go as fast as what goes through it, and would leave the
      // blocks there are before there are more: it ended in a flat face.
      if (settings.marked && !from.cut) {
        constexpr float fastest = 7 * unitsPerMeter;
        const float speed = std::sqrt(p.velocity.x * p.velocity.x + p.velocity.y * p.velocity.y + p.velocity.z * p.velocity.z);
        if (speed > fastest)
          for (int k = 0; k < 3; ++k)
            (&p.velocity.x)[k] *= fastest / speed;
      }
      p.radius = std::max(from.radius * unitsPerWorld, layer.densityCellSize);
      p.temperature = p.fuel = p.smoke = p.divergence = 0;
      p.coupleRateTemperature = p.coupleRateFuel = p.coupleRateDivergence = 0;
      p.coupleRateSmoke = from.cut ? 480.f : 0.f; // (all of it, in one step)
      if (settings.marked)
        p.coupleRateFuel = p.coupleRateSmoke;
      p.coupleRateVelocity = 60 * std::clamp(from.firm, 0.f, 1.f);
    };
    for (const auto &one : scene.pushes)
      push(one);

    if (profile) {
      if (s.version == 0) {
        static std::atomic<int> simulations{0};
        s.gpu.number = simulations++;
        const char *folder = std::getenv("REMIX_CONFIG_DIR");
        s.gpu.record = std::fopen(((folder ? std::string(folder) + "/" : std::string()) + "flow-" +
                                   std::to_string(s.gpu.number) + ".emitters")
                                      .c_str(),
                                  "wb");
        s.device->enableProfiler(s.context, &s.gpu, GpuProfile::take);
      }
      s.gpu.emitters += spheres.size();
      s.gpu.blocks += m_report.activeBlocks;
      NvFlowDeviceMemoryStats memory{};
      s.device->getMemoryStats(s.flowDevice, &memory);
      s.gpu.bytes = memory.deviceMemoryBytes;
      // And the emitters themselves, while the file is under 100 MB, for
      // flow/bench's scene `replay`: a step's count, then its parameters.
      if (s.gpu.record && std::ftell(s.gpu.record) < 100 << 20) {
        const uint32_t head[2] = {uint32_t(spheres.size()), uint32_t(steps)};
        std::fwrite(head, sizeof(head), 1, s.gpu.record);
        std::fwrite(spheres.data(), sizeof(spheres[0]), spheres.size(), s.gpu.record);
        std::fflush(s.gpu.record);
      }
    }
    std::vector<NvFlowUint8 *> sphereData(spheres.size());
    for (size_t i = 0; i < spheres.size(); ++i)
      sphereData[i] = reinterpret_cast<NvFlowUint8 *>(&spheres[i]);

    // The scene's surfaces: smoke and the blast's push stop at them (a
    // collision mesh, a band of 1.5 cells either side of each triangle).
    NvFlowEmitterMeshParams mesh = NvFlowEmitterMeshParams_default;
    std::vector<NvFlowUint8 *> meshData;
    if (scene.collision && scene.collision->count()) {
      if (s.collisionVersion != scene.collisionVersion) {
        const auto &t = *scene.collision;
        s.collisionPositions.resize(t.count() * 3);
        for (size_t i = 0; i < t.count() * 3; ++i)
          s.collisionPositions[i] = {t.positions[i * 3] * unitsPerWorld, t.positions[i * 3 + 1] * unitsPerWorld,
                                     t.positions[i * 3 + 2] * unitsPerWorld};
        s.collisionIndices.resize(t.count() * 3);
        for (size_t i = 0; i < s.collisionIndices.size(); ++i)
          s.collisionIndices[i] = int(i);
        s.collisionCounts.assign(t.count(), 3);
        s.collisionVersion = scene.collisionVersion;
        ++s.collisionUpload;
      }
      mesh.luid = emitterLuid - 1;
      mesh.velocityIsWorldSpace = NV_FLOW_TRUE;
      mesh.allocateMask = NV_FLOW_FALSE; // only where the smoke already is
      // A cell either side of each triangle (open meshes have no inside):
      // the flow stops there, so smoke goes no further, but what reaches the
      // surface stays, as the dust that settles on the ground does.
      const float band = layer.densityCellSize;
      mesh.minDistance = -band;
      mesh.maxDistance = band;
      mesh.velocity = {0, 0, 0};
      mesh.temperature = mesh.fuel = mesh.smoke = mesh.divergence = 0;
      mesh.coupleRateVelocity = 200;
      mesh.coupleRateDivergence = 200;
      mesh.coupleRateTemperature = 0;
      mesh.coupleRateFuel = 0;
      mesh.coupleRateSmoke = 0;
      mesh.applyPostPressure = NV_FLOW_TRUE;
      mesh.meshPositions = s.collisionPositions.data();
      mesh.meshPositionCount = s.collisionPositions.size();
      mesh.meshPositionVersion = s.collisionUpload;
      mesh.meshFaceVertexIndices = s.collisionIndices.data();
      mesh.meshFaceVertexIndexCount = s.collisionIndices.size();
      mesh.meshFaceVertexIndexVersion = s.collisionUpload;
      mesh.meshFaceVertexCounts = s.collisionCounts.data();
      mesh.meshFaceVertexCountCount = s.collisionCounts.size();
      mesh.meshFaceVertexCountVersion = s.collisionUpload;
      meshData.push_back(reinterpret_cast<NvFlowUint8 *>(&mesh));
    }
    NvFlowUint8 *layerData[1] = {reinterpret_cast<NvFlowUint8 *>(&layer)};
    NvFlowDatabaseTypeSnapshot types[3] = {
        {s.version + 1, &NvFlowGridSimulateLayerParams_NvFlowReflectDataType, layerData, 1u},
        {s.version + 1, &NvFlowGridEmitterSphereParams_NvFlowReflectDataType, sphereData.data(), sphereData.size()},
        {s.version + 1, &NvFlowGridEmitterMeshParams_NvFlowReflectDataType, meshData.data(), meshData.size()},
    };
    ++s.version;
    const float seconds = float(steps * stepSeconds);
    s.time += seconds;
    NvFlowGridParamsDescSnapshot snapshot{};
    snapshot.snapshot.version = s.version;
    snapshot.snapshot.typeSnapshots = types;
    snapshot.snapshot.typeSnapshotCount = 3u;
    snapshot.absoluteSimTime = s.time;
    snapshot.deltaTime = seconds;
    snapshot.globalForceClear = clear ? NV_FLOW_TRUE : NV_FLOW_FALSE;
    NvFlowGridParamsDesc params = {&snapshot, 1u};
    const auto beforeSimulate = std::chrono::steady_clock::now();
    s.grid->simulate(s.context, s.flowGrid, &params, NV_FLOW_FALSE);
    s.idle = false;
    const auto afterSimulate = std::chrono::steady_clock::now();

    // The newest readback the GPU has finished, if it is newer than the last.
    NvFlowGridRenderData render{};
    s.grid->getRenderData(s.context, s.flowGrid, &render);
    s.held.assign(render.bricks.targetIds, render.bricks.targetIds + render.bricks.targetIdCount);
    // (A step with nothing to export writes none, and no records come of it.)
    if (target.id)
      ++s.gpu.offered;
    if (target.id && render.bricks.targetWritten == target.id) {
      ++s.gpu.shared;
      target.open = {};
      s.written.push_back(target);
    }
    if (opened)
      opened(std::find(s.held.begin(), s.held.end(), target.id) != s.held.end());
    uint32_t bytes = m_report.volumeBytes;
    const auto collect = [&] {
      const NvFlowUint64 completed = s.contextInterface.getLastGlobalFrameCompleted(s.context);
      const NvFlowGridRenderDataBrickReadback *newest = nullptr;
      const auto newer = [&](const NvFlowGridRenderDataBrickReadback *list, NvFlowUint64 count) {
        for (NvFlowUint64 i = 0; i < count; ++i)
          if (list[i].globalFrameCompleted <= completed && list[i].globalFrameCompleted > s.decoded &&
              list[i].globalFrameCompleted >= s.shownFrom && list[i].data &&
              (!newest || list[i].globalFrameCompleted > newest->globalFrameCompleted))
            newest = &list[i];
      };
      newer(render.bricks.records, render.bricks.recordCount);
      const bool records = newest != nullptr;
      if (!records)
        newer(render.bricks.readbacks, render.bricks.readbackCount);
      if (newest && newest->count)
        s.bricks = std::max(newest->data[0], s.bricks - s.bricks / 64);
      {
        std::lock_guard guard(s.builder.lock);
        // The last finished volume, if it is of this grid.
        if (s.builder.ready) {
          s.builder.ready = false;
          if (s.builder.resultGeneration == s.generation) {
            m_volume = std::move(s.builder.result);
            bytes = s.builder.resultBytes;
          }
          s.builder.result.reset();
        }
        // The newest readback to the builder, if it is free.
        if (newest && !s.builder.queued && !s.builder.busy) {
          auto &job = s.builder.job;
          (records ? job.records : job.bricks).assign(newest->data, newest->data + newest->count);
          job.target = {};
          if (records) {
            // Its buffer; those of the steps before it, done too, are free.
            while (!s.written.empty() && !job.target.id) {
              if (uint32_t(s.written.front().id) == newest->data[2])
                job.target = std::move(s.written.front());
              s.written.pop_front();
            }
          }
          job.cellSize = layer.densityCellSize / unitsPerWorld;
          auto &limits = job.limits;
          limits = {};
          limits.maxBoxes = settings.maxBoxes;
          limits.temperatureContrast = settings.temperatureContrast;
          limits.emission = settings.emission;
          limits.metersPerUnit = frame.metersPerUnit;
          job.generation = s.generation;
          s.builder.queued = !records || job.target.id; // (else its buffer is gone)
          s.decoded = newest->globalFrameCompleted;
          if (s.builder.queued)
            s.builder.wake.notify_one();
        }
      }
    };
    collect();
    const auto beforeFlush = std::chrono::steady_clock::now();
    NvFlowUint64 flushed = 0;
    s.device->flush(s.queue, &flushed, nullptr, nullptr);
    s.flushed = flushed;
    // Nothing to be seen yet of what burns: a blast's first volume is not left
    // for the next step to find, which showed it three frames late. This is
    // beside the frame (runtime/physics.cpp StepThread).
    // (A few steps at most: a source may never show at all.)
    s.unseen = m_volume ? 0 : s.unseen + 1;
    const bool starting = s.unseen && s.unseen <= 6 &&
                          (!frame.sources.empty() || std::any_of(frame.explosions.begin(), frame.explosions.end(),
                                                                 [](const scene::Explosion &e) { return e.emitting; }));
    if (starting && s.device->waitForFrame) {
      s.device->waitForFrame(s.queue, flushed);
      collect();
    }
    if (s.catchUp > 0 && (s.catchUp -= steps) <= 0)
      s.shownFrom = flushed;
    if (profile && (s.version <= 3 || s.version % 60 == 0)) {
      using ms = std::chrono::duration<double, std::milli>;
      const auto end = std::chrono::steady_clock::now();
      std::fprintf(stderr, "[remix] Flow step %llu: params %.2f simulate %.2f readback %.2f flush %.2f ms\n",
                   (unsigned long long)s.version, ms(beforeSimulate - begin).count(),
                   ms(afterSimulate - beforeSimulate).count(), ms(beforeFlush - afterSimulate).count(),
                   ms(end - beforeFlush).count());
      if (m_volume)
        for (const auto &b : m_volume->boxes)
          std::fprintf(stderr, "[remix]   box %ux%ux%u bricks, cells of %.3g m, from (%.3g %.3g %.3g)\n", b.dims[0],
                       b.dims[1], b.dims[2], (b.max[0] - b.min[0]) / float(b.dims[0] * 8) * frame.metersPerUnit,
                       b.min[0], b.min[1], b.min[2]);
    }
    m_report.activeBlocks = s.grid->getActiveBlockCount(s.flowGrid);
    // Nothing left in the grid: Flow reads back nothing more, and the last
    // wisp it did would hang in the air.
    if (m_report.activeBlocks == 0 && frame.sources.empty() &&
        std::none_of(frame.explosions.begin(), frame.explosions.end(),
                     [](const scene::Explosion &e) { return e.emitting; })) {
      m_volume.reset();
      bytes = 0;
      s.decoded = s.flushed;
    }
    m_report.volumeBytes = bytes;
    m_report.latencyFrames =
        s.decoded ? uint32_t(std::min<uint64_t>(s.flushed - std::min(s.flushed, s.decoded), 255)) : 0;
    m_report.milliseconds =
        float(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    s.gpu.cpu += m_report.milliseconds;
    return m_volume;
  }
} // namespace remix::physics
