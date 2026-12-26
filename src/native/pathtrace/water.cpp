#include "pathtrace/gpu.h"
#include "runtime/pipelines.h"

#include <cstring>

namespace remix {
  using namespace trace::detail;

  // Waves on the water nearest the camera (TraceOptions::waterWaves; the
  // simulation is water.comp, what the tracer reads of it water_waves.glsl).
  // Water is found in the scene by its material: a translucent body with
  // Source's water normals. One surface at a time is simulated.
  namespace {
    constexpr uint32_t waterCellsPerSide = 512, waterLevels = 2, waterCellBytes = 24;
    constexpr VkDeviceSize waterHeaderBytes = 1024; // water_waves.glsl waterHeader
    constexpr float waterReach = 40;                // metres from the camera to the surface at most

    struct WaterHeader {
      float plane[4];
      int32_t window[4], previousWindow[4];
      float body[4], motion[4];
      uint32_t config[4];
      float impulses[8][4];
      float kernel[52];
    };
    static_assert(sizeof(WaterHeader) <= waterHeaderBytes);

    bool isWater(const scene::Material &m) {
      return m.transmission && m.transmittanceDistance > 0 && m.thinWallThickness == 0 && m.normalEncoding == 5;
    }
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

  // The water surfaces of the scene: each surface's level parts as boxes.
  void PathTracer::Gpu::findWater(const RasterRenderer &resources, uint32_t up) {
    auto &w = water;
    w.surfaces.clear();
    const auto add = [&](const scene::Draw &draw) {
      if (!draw.material || !draw.surface || !draw.traced() || !isWater(*draw.material))
        return;
      const auto &m = draw.model;
      const auto &s = *draw.surface;
      for (size_t t = 0; t + 2 < s.indices.size(); t += 3) {
        float p[3][3];
        for (int c = 0; c < 3; ++c) {
          const auto &v = s.vertices[s.indices[t + c]].position;
          for (int a = 0; a < 3; ++a)
            p[c][a] = m[a] * v[0] + m[4 + a] * v[1] + m[8 + a] * v[2] + m[12 + a];
        }
        const float level = p[0][up];
        if (std::fabs(p[1][up] - level) > .1f || std::fabs(p[2][up] - level) > .1f)
          continue; // a fall's side, not a surface that can hold waves
        auto found = std::find_if(w.surfaces.begin(), w.surfaces.end(), [&](const WaterSurface &o) {
          return o.surface == draw.surface.get() && std::fabs(o.low[up] - level) < .5f;
        });
        if (found == w.surfaces.end()) {
          if (w.surfaces.size() >= 1024)
            return;
          WaterSurface next;
          next.surface = draw.surface.get();
          std::copy_n(p[0], 3, next.low);
          std::copy_n(p[0], 3, next.high);
          found = w.surfaces.insert(w.surfaces.end(), next);
        }
        for (const auto &corner : p)
          for (int a = 0; a < 3; ++a) {
            found->low[a] = std::min(found->low[a], corner[a]);
            found->high[a] = std::max(found->high[a], corner[a]);
          }
      }
    };
    for (const auto &draw : resources.draws())
      add(draw);
    if (resources.staticDrawn())
      resources.forEachStatic([&](const scene::RetainedInstance &entry) {
        for (const auto &draw : entry.records)
          add(draw);
      });
  }

  // Returns whether there are waves this frame (the scene changes then).
  bool PathTracer::Gpu::configureWater(VkCommandBuffer command, Frame &frame, const TraceOptions &options,
                                       const RasterRenderer &resources) {
    auto &w = water;
    frame.waterField = 0;
    w.steps = 0;
    const char *inactive = !options.waterWaves  ? "not requested"
                           : software           ? "needs ray queries"
                           : options.accumulate ? "accumulation is on"
                           : w.failed           ? "its pass failed to compile"
                                                : nullptr;
    if (inactive) {
      if (w.cells)
        retiredBuffers.push_back(std::move(w.cells));
      return false;
    }
    const uint32_t up = std::min(options.volumetricUpAxis, 2u), axes[2] = {up == 0 ? 1u : 0u, up == 2 ? 1u : 2u};
    const float units = std::max(options.sceneScale, 1e-6f);
    if (w.frames++ % 32 == 0)
      findWater(resources, up);
    // The nearest surface; the one simulated keeps its place until another is clearly nearer.
    const WaterSurface *nearest = nullptr;
    float distance = waterReach / units;
    for (const auto &s : w.surfaces) {
      float d2 = 0;
      for (int a = 0; a < 3; ++a) {
        const float d = std::max({s.low[a] - frame.eye[a], frame.eye[a] - s.high[a], 0.f});
        d2 += d * d;
      }
      const bool current = w.valid && std::fabs(s.high[up] - w.height) < .1f;
      const float d = std::sqrt(d2) - (current ? 1 / units : 0);
      if (d < distance)
        distance = d, nearest = &s;
    }
    if (!nearest) {
      w.valid = false;
      return false;
    }
    try {
      if (!w.layout) {
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
        const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .setLayoutCount = 1,
                                                 .pSetLayouts = &setLayout,
                                                 .pushConstantRangeCount = 1,
                                                 .pPushConstantRanges = &range};
        check(pipeline::createPipelineLayout(device, &info, nullptr, &w.layout));
      }
      if (!w.simulate)
        createLightingPipelines({{trace::Stage::water, w.layout, &w.simulate, false, false, false, false}});
      if (!w.simulate)
        return false;
      if (!w.cells) {
        w.cells = buffer(waterHeaderBytes +
                             VkDeviceSize(waterCellsPerSide) * waterCellsPerSide * waterCellBytes * waterLevels,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        w.valid = false;
      }
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error != VK_NOT_READY) // (still compiling: later)
        w.failed = true;
      return false;
    }
    const float height = nearest->high[up], cell = std::clamp(options.waterWaveCell, .01f, .5f) / units;
    const bool fresh = !w.valid || std::fabs(height - w.height) > .1f || cell != w.cell || up != w.up;
    const auto now = std::chrono::steady_clock::now();
    const float seconds =
        fresh ? 1 / 60.f : std::clamp(std::chrono::duration<float>(now - w.time).count(), 1e-4f, 1 / 15.f);
    w.time = now;
    w.steps = uint32_t(std::ceil(seconds * 60 - .05f));
    w.steps = std::clamp(w.steps, 1u, 4u);
    WaterHeader header = {};
    header.plane[0] = height;
    header.plane[1] = .25f / units * .1f + .05f;
    for (uint32_t level = 0; level < waterLevels; ++level) {
      const float size = level ? cell * 4 : cell;
      header.plane[2 + level] = size;
      for (int a = 0; a < 2; ++a)
        // (Moves eight cells at a time: a group's cells stay together.)
        header.window[level * 2 + a] =
            int32_t(std::floor(frame.eye[axes[a]] / size / 8)) * 8 - int32_t(waterCellsPerSide / 2);
    }
    std::memcpy(header.previousWindow, fresh ? header.window : w.window, sizeof(header.window));
    std::memcpy(w.window, header.window, sizeof(w.window));
    // The player stands under the camera: 1.6 m of them, narrow.
    const float eyeAbove = (frame.eye[up] - height) * units;
    header.body[0] = frame.eye[axes[0]];
    header.body[1] = frame.eye[axes[1]];
    header.body[2] = options.waterWavePlayer && eyeAbove > -.1f ? std::max(1.6f - eyeAbove, 0.f) : 0.f;
    header.body[3] = .3f;
    header.motion[0] = seconds / float(w.steps);
    header.motion[1] = std::max(options.waterWaveDamping, 0.f);
    header.motion[2] = std::max(options.waterWaveStrength, 0.f);
    header.motion[3] = units;
    header.config[0] = waterCellsPerSide;
    header.config[2] = up;
    header.config[3] = fresh;
    // Explosions and splashes at the surface since the last frame.
    for (const auto &blast : resources.flowRender().blasts) {
      if (blast.serial <= w.lastBlast)
        continue;
      w.lastBlast = blast.serial;
      // (A splash's drops fly up: its place is told a little above the water.)
      const float away = std::fabs(blast.position[up] - height), within = std::max(blast.radius * 2, .5f / units);
      if (away > within || header.config[1] >= std::size(header.impulses))
        continue;
      auto &impulse = header.impulses[header.config[1]++];
      impulse[0] = blast.position[axes[0]];
      impulse[1] = blast.position[axes[1]];
      impulse[2] = std::max(blast.radius, cell * 2);
      impulse[3] = blast.strength * options.waterWaveStrength * (1 - .5f * away / within);
    }
    std::copy(std::begin(verticalDerivative), std::end(verticalDerivative), header.kernel);
    w.valid = true;
    w.height = height;
    w.cell = cell;
    w.up = up;
    // Last frame's tracing has read it.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdUpdateBuffer(command, w.cells->handle, 0, sizeof(header), &header);
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    frame.waterField = w.cells->address;
    return true;
  }

  void PathTracer::Gpu::recordWater(VkCommandBuffer command) {
    auto &w = water;
    if (!w.steps)
      return;
    gpu::GpuScope scope(command, "Water waves");
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, w.simulate);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, w.layout, 0, 1, &set, 0, nullptr);
    const auto pass = [&](uint32_t which) {
      for (uint32_t level = 0; level < waterLevels; ++level) {
        const uint32_t push[2] = {which, level};
        vkCmdPushConstants(command, w.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vkCmdDispatch(command, waterCellsPerSide / 8, waterCellsPerSide / 8, 1);
      }
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    pass(0); // what is in the water
    pass(1); // how that changed
    for (uint32_t step = 0; step < w.steps; ++step) {
      pass(2);
      pass(3);
    }
    pass(4); // slopes, for the tracer
  }
} // namespace remix
