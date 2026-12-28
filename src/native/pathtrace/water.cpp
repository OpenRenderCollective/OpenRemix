#include "pathtrace/gpu.h"
#include "runtime/pipelines.h"

#include <bit>
#include <cstring>
#include <utility>

namespace remix {
  using namespace trace::detail;

  // Waves on the water near the camera (TraceOptions::waterWaves; the
  // simulation is water.comp, what the tracer reads of it water_waves.glsl).
  // The bodies of water and the mesh that moves with their waves are
  // scene/water.h's; the mesh's vertices are placed by vertex-skin.comp.
  namespace {
    constexpr uint32_t waterLevels = 4;
    constexpr uint32_t waterSide[waterLevels] = {1024, 512, 512, 512};
    constexpr VkDeviceSize waterMaskBytes = 1024, waterHeaderBytes = 4096;
    // water_waves.glsl waterCells: six words a cell, one a tile.
    constexpr VkDeviceSize waterLevelBytes(uint32_t side) {
      return VkDeviceSize(side) * side * 24 + VkDeviceSize(side / 8) * (side / 8) * 4;
    }
    static_assert(waterLevelBytes(1024) == 25231360 && waterLevelBytes(512) == 6307840);
    // water.comp WaterLists: twelve indirect dispatches, then the tiles' lists.
    constexpr VkDeviceSize waterListsAt =
        waterHeaderBytes + waterLevelBytes(1024) + (waterLevels - 1) * waterLevelBytes(512);
    static_assert(waterListsAt == 44158976);
    constexpr uint32_t waterTiles = 128 * 128 + (waterLevels - 1) * 64 * 64;
    static_assert(waterTiles == 28672);
    // water_waves.glsl WaterSpray: its state, the throws, the drops.
    constexpr VkDeviceSize waterSprayAt = waterListsAt + 3 * waterLevels * 16 + 3 * waterTiles * 4;
    static_assert(waterSprayAt == 44503232);
    // water.comp ShoreWords: the shores' map, five words a cell of window 2,
    // then their waves, one a cell of windows 0 to 2.
    constexpr VkDeviceSize waterShoreAt = waterSprayAt + 16 + 1024 * 16 + scene::waterDrops * 32;
    static_assert(waterShoreAt == 44781776);
    constexpr VkDeviceSize waterBytes =
        waterShoreAt + VkDeviceSize(5) * 512 * 512 * 4 + (1024 * 1024 + VkDeviceSize(2) * 512 * 512) * 4;
    // Waves on beaches: seconds between two, and how far out they rise (m).
    constexpr float shorePeriod = 4.5f, shoreReach = 22;

    struct WaterHeader {
      uint64_t next;
      float height, tolerance;
      float cells[4];
      int32_t windows[4][2], previousWindows[4][2];
      float body[4], motion[4];
      uint32_t config[4];
      float mesh[4], mask[4], uvAxes[2][4];
      float impulses[8][4];
      float kernel[52];
      float shore[4];
      uint32_t ground[4];
    };
    static_assert(offsetof(WaterHeader, windows) == 32 && offsetof(WaterHeader, body) == 96 &&
                  offsetof(WaterHeader, mesh) == 144 && offsetof(WaterHeader, impulses) == 208 &&
                  offsetof(WaterHeader, kernel) == 336 && offsetof(WaterHeader, shore) == 544 &&
                  offsetof(WaterHeader, ground) == 560 && sizeof(WaterHeader) <= waterMaskBytes);

    // |k|, the vertical derivative of deep water waves of wave number k (per
    // cell), as a symmetric convolution over 13 x 13 cells: this quadrant. A
    // least squares fit, exactly zero for a level surface and nowhere below it
    // (which would make waves grow): waves 3 to 24 cells long keep within a
    // tenth of their speed, longer ones are slower.
    constexpr float verticalDerivative[49] = {
        2.038127f,  -0.244714f, -0.029120f, -0.000212f, -0.002858f, -0.001918f, -0.001888f, -0.244714f, -0.129725f,
        -0.012820f, -0.000336f, -0.003638f, -0.001120f, -0.002377f, -0.029120f, -0.012820f, 0.001340f,  -0.002396f,
        -0.003046f, -0.000207f, -0.003275f, -0.000212f, -0.000336f, -0.002396f, -0.003590f, -0.001330f, 0.000472f,
        -0.004649f, -0.002858f, -0.003638f, -0.003046f, -0.001330f, 0.000796f,  0.000485f,  -0.010143f, -0.001918f,
        -0.001120f, -0.000207f, 0.000472f,  0.000485f,  -0.008882f, 0.000000f,  -0.001888f, -0.002377f, -0.003275f,
        -0.004649f, -0.010143f, 0.000000f,  0.000000f,
    };
  } // namespace

  bool PathTracer::waterOver(const float p[3], float deep, float &height) const {
    return m_gpu->waterBodies.surfaceOver(p, deep, height);
  }

  bool PathTracer::Gpu::waterPipeline() {
    auto &w = water;
    if (w.simulate || w.failed)
      return w.simulate != VK_NULL_HANDLE;
    try {
      if (!w.layout) {
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
        const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .setLayoutCount = 1,
                                                 .pSetLayouts = &setLayout,
                                                 .pushConstantRangeCount = 1,
                                                 .pPushConstantRanges = &range};
        check(pipeline::createPipelineLayout(device, &info, nullptr, &w.layout));
      }
      createLightingPipelines({{trace::Stage::water, w.layout, &w.simulate, false, false, false, false}});
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error != VK_NOT_READY) // (still compiling: later)
        w.failed = true;
    }
    return w.simulate != VK_NULL_HANDLE;
  }

  // The field whose waves a body's mesh takes this frame: last frame's. 0: none
  // yet, and its mesh is not shown.
  VkDeviceAddress PathTracer::Gpu::waterMeshField(uint32_t slot, bool spray) {
    if (slot >= std::size(water.bodies))
      return 0;
    auto &b = water.bodies[slot];
    if (!b.cells || !b.valid || !water.running || b.generation != water.wanted.bodies[slot].generation)
      return 0;
    if (spray)
      return b.cells->address + 1;
    b.meshed = true;
    return b.cells->address;
  }

  // Returns whether there are waves this frame (the scene changes then).
  bool PathTracer::Gpu::configureWater(VkCommandBuffer command, Frame &frame, const TraceOptions &options,
                                       const RasterRenderer &resources) {
    auto &w = water;
    frame.waterField = 0;
    w.steps = 0;
    const auto now = std::chrono::steady_clock::now();
    const float seconds = std::clamp(std::chrono::duration<float>(now - w.time).count(), 1e-4f, 1 / 15.f);
    const auto before = std::exchange(w.time, now);
    ++w.frames;
    const bool wanted = options.waterWaves && !software && !options.accumulate &&
                        std::any_of(w.wanted.bodies.begin(), w.wanted.bodies.end(),
                                    [](const scene::WaterBody &b) { return b.generation != 0; });
    w.running = wanted && waterPipeline();
    for (uint32_t slot = 0; slot < scene::waterSlots; ++slot) {
      auto &b = w.bodies[slot];
      if (!w.running || b.generation != w.wanted.bodies[slot].generation) {
        b.valid = false;
        b.generation = w.wanted.bodies[slot].generation;
      }
      if (b.cells && (!w.running || !b.generation) && ++b.idle > 240) // seconds later: its memory
        retiredBuffers.push_back(std::move(b.cells));
    }
    if (!w.running) {
      for (auto &b : w.bodies)
        b.meshed = false;
      return false;
    }
    // Out of view every second frame does (the waves show in reflections yet).
    const bool unseen = std::none_of(w.wanted.bodies.begin(), w.wanted.bodies.end(),
                                     [](const scene::WaterBody &b) { return b.generation && b.seen; });
    if (unseen && w.frames % 2 && w.field &&
        std::all_of(std::begin(w.bodies), std::end(w.bodies), [](const auto &b) { return !b.generation || b.valid; }) &&
        std::none_of(std::begin(w.bodies), std::end(w.bodies), [](const auto &b) { return b.meshed; })) {
      w.time = before;
      frame.waterField = w.field;
      return true;
    }
    const uint32_t up = w.wanted.up, axes[2] = {up == 0 ? 1u : 0u, up == 2 ? 1u : 2u};
    const float units = 1 / w.wanted.unitsPerMeter, cell = std::clamp(options.waterWaveCell, .005f, .5f) / units;
    w.steps = std::clamp(uint32_t(std::ceil(seconds * 60 - .05f)), 1u, 4u);
    // (Starts anew after five hours: whole periods.)
    w.shoreClock = std::fmod(w.shoreClock + seconds, shorePeriod * 4096);
    const auto &blasts = resources.flowRender().blasts;
    // Last frame's tracing, and this frame's mesh, have read the fields.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    for (uint32_t slot = scene::waterSlots; slot-- > 0;) {
      auto &b = w.bodies[slot];
      const auto &body = w.wanted.bodies[slot];
      if (!b.generation)
        continue;
      b.idle = 0;
      if (!b.cells) {
        try {
          b.cells = buffer(waterBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                           VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        } catch (VkResult error) {
          if (error == VK_ERROR_DEVICE_LOST)
            throw;
          w.failed = true; // no memory for it
          w.steps = 0;
          return frame.waterField != 0;
        }
        b.valid = false;
      }
      const bool fresh = !b.valid || cell != b.cell;
      WaterHeader header = {};
      header.next = frame.waterField;
      header.height = body.height;
      header.tolerance = .025f / units + .05f;
      for (uint32_t level = 0; level < waterLevels; ++level) {
        const float size = cell * float(1u << 2 * level);
        header.cells[level] = size;
        for (int a = 0; a < 2; ++a)
          // (By whole tiles.)
          header.windows[level][a] =
              int32_t(std::floor(frame.eye[axes[a]] / size / 8)) * 8 - int32_t(waterSide[level] / 2);
      }
      std::memcpy(header.previousWindows, fresh ? header.windows : b.windows, sizeof(header.windows));
      std::memcpy(b.windows, header.windows, sizeof(b.windows));
      // The player stands under the camera: 1.6 m of them, narrow.
      const float eyeAbove = (frame.eye[up] - body.height) * units;
      header.body[0] = frame.eye[axes[0]];
      header.body[1] = frame.eye[axes[1]];
      header.body[2] = options.waterWavePlayer && eyeAbove > -.1f ? std::max(1.6f - eyeAbove, 0.f) : 0.f;
      header.body[3] = .3f;
      header.motion[0] = seconds / float(w.steps);
      header.motion[1] = std::max(options.waterWaveDamping, 0.f);
      header.motion[2] = std::max(options.waterWaveStrength, 0.f);
      header.motion[3] = units;
      header.config[1] = up;
      header.config[2] = fresh;
      header.config[3] = uint32_t(w.frames);
      std::copy_n(body.centre, 2, header.mesh);
      header.mesh[2] = scene::waterMeshReach / units;
      header.mesh[3] = b.meshed && !fresh ? 1.f : 0.f;
      std::copy_n(body.maskOrigin, 2, header.mask);
      header.mask[2] = body.maskCell;
      for (int i = 0; i < 2; ++i)
        std::copy_n(body.uv[i], 3, header.uvAxes[i]);
      header.uvAxes[0][3] = std::max(options.waterFoam, 0.f);
      header.uvAxes[1][3] = std::max(options.waterSpray, 0.f);
      // Explosions and splashes at the surface since the last frame.
      for (const auto &blast : blasts) {
        if (blast.serial <= w.lastBlast)
          continue;
        // (A splash's drops fly up: its place is told a little above the water.)
        const float away = std::fabs(blast.position[up] - body.height),
                    within = std::max(blast.radius * 2, .5f / units);
        if (away > within || header.config[0] >= std::size(header.impulses))
          continue;
        auto &impulse = header.impulses[header.config[0]++];
        impulse[0] = blast.position[axes[0]];
        impulse[1] = blast.position[axes[1]];
        impulse[2] = std::max(blast.radius, cell * 3);
        impulse[3] = blast.strength * options.waterWaveStrength * (1 - .5f * away / within);
      }
      std::copy(std::begin(verticalDerivative), std::end(verticalDerivative), header.kernel);
      if (!b.valid) {
        // Wind needs open water to raise waves: none on a pool, all on a lake.
        uint32_t covered = 0;
        if (body.mask)
          for (const uint32_t word : *body.mask)
            covered += uint32_t(std::popcount(word));
        const float across = std::sqrt(float(covered)) * body.maskCell * units;
        b.fetch = std::clamp((across - 12) / 28, 0.f, 1.f);
      }
      header.shore[0] = std::max(options.waterShore, 0.f) * .32f * b.fetch;
      header.shore[1] = w.shoreClock;
      header.shore[2] = shorePeriod;
      header.shore[3] = shoreReach;
      header.ground[0] = options.waterShoreTerrain;
      b.shore = header.shore[0] > 0;
      b.charted = b.charted && b.shore && !fresh;
      if (!b.valid) {
        // Another body, or a new buffer: everything asleep, and its coverage.
        vkCmdFillBuffer(command, b.cells->handle, 0, VK_WHOLE_SIZE, 0);
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        if (body.mask)
          vkCmdUpdateBuffer(command, b.cells->handle, waterMaskBytes, body.mask->size() * 4, body.mask->data());
      }
      vkCmdUpdateBuffer(command, b.cells->handle, 0, sizeof(header), &header);
      uint32_t groups[3 * waterLevels][4];
      for (auto &g : groups)
        g[0] = 0, g[1] = g[2] = 1, g[3] = 0;
      vkCmdUpdateBuffer(command, b.cells->handle, waterListsAt, sizeof(groups), groups);
      vkCmdFillBuffer(command, b.cells->handle, waterSprayAt + 4, 4, 0); // no throws yet
      b.valid = true;
      b.cell = cell;
      b.meshed = false;
      frame.waterField = b.cells->address;
    }
    if (!blasts.empty())
      w.lastBlast = std::max(w.lastBlast, blasts.back().serial);
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    w.field = frame.waterField;
    return frame.waterField != 0;
  }

  void PathTracer::Gpu::recordWater(VkCommandBuffer command) {
    auto &w = water;
    if (!w.steps)
      return;
    gpu::GpuScope scope(command, "Water waves");
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, w.simulate);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, w.layout, 0, 1, &set, 0, nullptr);
    const auto dispatched = [&] {
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    };
    const auto bind = [&](const auto &b, uint32_t which, uint32_t level, uint32_t turn) {
      const struct {
        VkDeviceAddress field;
        uint32_t pass, level, steps, turn;
      } push = {b.cells->address, which, level, w.steps, turn};
      vkCmdPushConstants(command, w.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    };
    // Passes 5, 6 and 9 go over every tile and list the ones the others run on.
    const auto pass = [&](uint32_t which) {
      const bool drops = which == 7 || which == 8, lists = which == 5 || which == 6 || which == 9;
      const uint32_t levels = drops ? 1 : which == 11 ? 3 : waterLevels;
      for (const auto &b : w.bodies)
        for (uint32_t level = 0; b.valid && level < levels; ++level) {
          bind(b, which, level, 0);
          if (drops)
            vkCmdDispatch(command, which == 7 ? scene::waterDrops / 64 : 1, 1, 1);
          else if (lists)
            vkCmdDispatch(command, waterSide[level] / 64, waterSide[level] / 64, 1);
          else
            vkCmdDispatchIndirect(command, b.cells->handle,
                                  waterListsAt +
                                      ((which == 0 ? 0 : which == 4 || which == 11 ? 2 : 1) * waterLevels + level) * 16);
        }
      dispatched();
    };
    // The map of the shores: a quarter of it, or a new one in eight turns.
    for (uint32_t turn = 1; turn <= 8; ++turn) {
      bool any = false;
      for (auto &b : w.bodies)
        if (b.valid && b.shore && (!b.charted || turn == 1)) {
          bind(b, 10, 2, b.charted ? 0 : turn);
          vkCmdDispatch(command, waterSide[2] / 8, waterSide[2] / 8, 1);
          any = true;
        }
      if (!any)
        break;
      dispatched();
    }
    for (auto &b : w.bodies)
      b.charted = b.valid && b.shore;
    pass(5); // the tiles to look into
    pass(0); // what is in the water
    pass(6); // the tiles to simulate
    pass(1); // how that changed
    for (uint32_t step = 0; step < w.steps; ++step) {
      pass(2);
      pass(3);
    }
    pass(9); // the tiles the tracer reads
    pass(11); // the waves on beaches
    pass(4); // slopes and foam, for the tracer
    pass(7); // the spray
    pass(8);
  }
} // namespace remix
