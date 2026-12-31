#include "pathtrace/gpu.h"

#include <cstring>

namespace remix {
  using namespace trace::detail;

  namespace {
    // caustics.glsl CausticFrame, then the casters.
    struct Header {
      uint32_t counts[4]; // casters, rays, flags, the most pixels a landing visits
      float u[4], v[4];
      float window[4]; // a metre, half, dispersion, a pixel's size over the camera's w
      uint64_t casters = 0, landings = 0, receivers = 0, light = 0, cells = 0, reserved = 0;
    };
    static_assert(sizeof(Header) == 112);
    constexpr VkDeviceSize landingBytes = 48;
    constexpr uint32_t splatVisits = 192;
    constexpr VkDeviceSize cellBytes = (VkDeviceSize(16) << 20) + 16; // caustics.glsl causticCellCount, and one
  } // namespace

  // The sun's light that glass and water bend and metal and glass reflect
  // (caustics.glsl): rays traced from the sun each frame, which light the
  // pixels they land on.
  void PathTracer::Gpu::configureCaustics(Frame &frame, const TraceOptions &options, VkExtent2D extent) {
    auto &c = caustics;
    frame.causticMap = 0;
    c.upload.clear();
    c.rays = 0;
    c.pending = false;
    const float *d = frame.direction;
    const bool sunlit =
        std::hypot(d[0], d[1], d[2]) > 0 && (frame.radiance[0] > 0 || frame.radiance[1] > 0 || frame.radiance[2] > 0);
    if (!options.caustics || options.causticsBrightness <= 0 || software || !sunlit)
      return;
    // The static set is searched again only when it changes.
    const uint64_t generation = tables.staticGeneration();
    if (!generation || generation != c.staticGeneration) {
      c.staticGeneration = generation;
      c.statics.clear();
      for (const auto &input : tables.staticInputs())
        if (input.causticSurfaces)
          c.statics.push_back(input);
    }
    c.bodies.clear();
    for (const auto &input : c.statics)
      c.bodies.push_back(trace::causticBounds(input));
    for (const auto &input : tables.dynamicInputs())
      if (input.causticSurfaces)
        c.bodies.push_back(trace::causticBounds(input));
    if (c.bodies.empty())
      return;
    if ((!c.trace || !c.receive || !c.splat || !c.merge) && !c.pipelineFailed) {
      try {
        createLightingPipelines({{trace::Stage::causticTrace, layout, &c.trace, false, false, false, false},
                                 {trace::Stage::causticReceive, layout, &c.receive, false, false, false, false},
                                 {trace::Stage::causticSplat, layout, &c.splat, false, false, false, false},
                                 {trace::Stage::causticMerge, layout, &c.merge, false, false, false, false}});
      } catch (VkResult error) {
        // Still compiling in the background: retry on a later frame.
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (error != VK_NOT_READY)
          c.pipelineFailed = true;
      }
    }
    if (!c.trace || !c.receive || !c.splat || !c.merge) {
      c.pending = !c.pipelineFailed; // (until then glass passes the sun as any sheet does)
      return;
    }
    const auto at = [&](float x, float y) { // the way the camera sees that place of the view
      const auto &m = frame.inverseCameraRelative;
      std::array<float, 3> p{};
      const float w = m[3] * x + m[7] * y + m[11] + m[15];
      for (int k = 0; k < 3; ++k)
        p[k] = (m[k] * x + m[4 + k] * y + m[8 + k] + m[12 + k]) / w;
      const float length = std::hypot(p[0], p[1], p[2]);
      for (float &k : p)
        k /= std::max(length, 1e-20f);
      return p;
    };
    const auto forward = at(0, 0);
    const auto &view = frame.camera;
    const float pixel = 2 / (float(extent.height) * std::max(std::hypot(view[1], view[5], view[9]), 1e-20f));
    trace::CausticWindow window(d, frame.eye, forward.data(), 1 / options.sceneScale);
    window.view(&frame.camera[0]);
    const uint32_t budget = trace::causticRays(options.causticsQuality);
    const float dispersion = std::clamp(options.causticsDispersion, 0.f, 1.f);
    c.rays =
        trace::causticCasters(c.bodies, window, budget, dispersion > 0, options.causticsMirrors, c.casters, c.sides);
    if (!c.rays)
      return;
    const auto need = [&](std::unique_ptr<Buffer> &held, VkDeviceSize bytes) {
      if (held && held->size >= bytes)
        return;
      auto next = buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      if (held)
        retiredBuffers.push_back(std::move(held));
      held = std::move(next);
    };
    const VkDeviceSize pixels = VkDeviceSize(extent.width) * extent.height;
    try {
      need(c.frame, sizeof(Header) + trace::causticCasterLimit * sizeof(trace::CausticCaster));
      need(c.landings, VkDeviceSize(std::max(c.rays, budget + budget / 2)) * landingBytes);
      need(c.receivers, pixels * 16);
      VkDeviceSize texels = 0; // of the view's picture and the smaller ones (caustics.glsl causticLevels)
      for (uint32_t level = 0; level < 4; ++level) {
        const uint32_t past = (1u << level) - 1;
        texels += VkDeviceSize((extent.width + past) >> level) * ((extent.height + past) >> level);
      }
      need(c.light, texels * 12);
      need(c.cells, cellBytes);
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      c.rays = 0;
      return;
    }
    Header header = {};
    header.counts[0] = uint32_t(c.casters.size());
    header.counts[1] = c.rays;
    header.counts[2] = options.causticsMirrors ? 1 : 0;
    header.counts[3] = splatVisits;
    std::copy(window.u.begin(), window.u.end(), header.u);
    std::copy(window.v.begin(), window.v.end(), header.v);
    header.u[3] = float(window.center[0]);
    header.v[3] = float(window.center[1]);
    header.window[0] = window.metre;
    header.window[1] = window.reach;
    header.window[2] = dispersion;
    header.window[3] = pixel;
    header.casters = c.frame->address + sizeof(Header);
    header.landings = c.landings->address;
    header.receivers = c.receivers->address;
    header.light = c.light->address;
    header.cells = c.cells->address;
    c.upload.resize(sizeof(header) + c.casters.size() * sizeof(trace::CausticCaster));
    std::memcpy(c.upload.data(), &header, sizeof(header));
    std::memcpy(c.upload.data() + sizeof(header), c.casters.data(), c.casters.size() * sizeof(trace::CausticCaster));
    c.pixels[0] = extent.width;
    c.pixels[1] = extent.height;
    frame.causticMap = c.frame->address;
  }

  // The rays, before any pass that is lit by them.
  void PathTracer::Gpu::recordCaustics(VkCommandBuffer command) {
    auto &c = caustics;
    if (!c.rays)
      return;
    gpu::GpuScope scope(command, "Caustics: rays from the sun");
    // Last frame's lighting has read what is written here.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    for (size_t done = 0; done < c.upload.size(); done += 65536) // (the most one update takes)
      vkCmdUpdateBuffer(command, c.frame->handle, done, std::min<size_t>(c.upload.size() - done, 65536),
                        c.upload.data() + done);
    vkCmdFillBuffer(command, c.cells->handle, 0, cellBytes, 0);
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    bindTrace(command, c.trace, layout, defaultFeatures);
    vkCmdDispatch(command, (c.rays + 63) / 64, 1, 1);
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
  }

  // Onto the pixels: once what each shows is known, mirrors and glass included.
  void PathTracer::Gpu::recordCausticLight(VkCommandBuffer command) {
    auto &c = caustics;
    if (!c.rays)
      return;
    gpu::GpuScope scope(command, "Caustics: light on the pixels");
    const auto between = [&] {
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    bindTrace(command, c.receive, layout, defaultFeatures);
    vkCmdDispatch(command, (c.pixels[0] + 7) / 8, (c.pixels[1] + 7) / 8, 1);
    between();
    bindTrace(command, c.splat, layout, defaultFeatures);
    vkCmdDispatch(command, (c.rays + 63) / 64, 1, 1);
    between();
    bindTrace(command, c.merge, layout, defaultFeatures);
    vkCmdDispatch(command, (c.pixels[0] + 7) / 8, (c.pixels[1] + 7) / 8, 1);
    between();
  }
} // namespace remix
