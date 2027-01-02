#include "pathtrace/gpu.h"

#include <cstring>

namespace remix {
  using namespace trace::detail;

  namespace {
    // caustics.glsl CausticFrame, then the lamps and the casters.
    struct Header {
      uint32_t counts[4]; // casters, rays, flags, the most pixels a landing visits
      float u[4], v[4];
      float window[4]; // a metre, half, dispersion, a pixel's size over the camera's w
      uint64_t casters = 0, landings = 0, receivers = 0, light = 0, cells = 0, lamps = 0;
      float planes[5][4]; // of the view, facing in
      float unit[4];      // what the light is given in, its inverse, lamps, whether the sun is traced
    };
    static_assert(sizeof(Header) == 208);
    // Where the casters start: past the lamps.
    constexpr size_t casterOffset = sizeof(Header) + trace::causticLampLimit * sizeof(trace::CausticLamp);
    constexpr VkDeviceSize landingBytes = 48;
    constexpr uint32_t splatVisits = 128;
    constexpr VkDeviceSize cellBytes = (VkDeviceSize(16) << 20) + 16; // caustics.glsl causticCellCount, and one
  } // namespace

  // The light that glass and water bend and metal and glass reflect
  // (caustics.glsl): rays traced from the sun and the lamps each frame, which
  // light the pixels they land on.
  void PathTracer::Gpu::configureCaustics(Frame &frame, const TraceOptions &options, VkExtent2D extent) {
    auto &c = caustics;
    frame.causticMap = 0;
    c.upload.clear();
    c.rays = 0;
    c.pending = false;
    const float *d = frame.direction;
    const bool lampLit = options.causticsLocalLights && frame.localConfig[0] != 0;
    const bool sunlit =
        std::hypot(d[0], d[1], d[2]) > 0 && (frame.radiance[0] > 0 || frame.radiance[1] > 0 || frame.radiance[2] > 0);
    if (!options.caustics || options.causticsBrightness <= 0 || software || !(sunlit || lampLit))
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
    // What a pixel spans.
    const auto &view = frame.camera;
    const float pixel = 2 / (float(extent.height) * std::max(std::hypot(view[1], view[5], view[9]), 1e-20f));
    const float metre = 1 / options.sceneScale, down[3] = {0, 0, -1};
    trace::CausticWindow window(sunlit ? d : down, frame.eye, metre);
    window.view(&frame.camera[0]);
    const uint32_t budget = trace::causticRays(options.causticsQuality);
    const float dispersion = std::clamp(options.causticsDispersion, 0.f, 1.f);
    // The light is given in the brightest's: the sun's or a lamp's.
    float unit = sunlit ? std::max({frame.radiance[0], frame.radiance[1], frame.radiance[2]}) : 0;
    c.lamps.clear();
    if (lampLit)
      trace::causticLamps(lightBvh.emitters(), c.bodies, frame.eye, metre, frame.localScale[0], unit, c.lamps, unit);
    c.casters.clear();
    c.rays = 0;
    if (sunlit)
      c.rays = trace::causticCasters(c.bodies, window, c.lamps.empty() ? budget : budget / 10 * 7, dispersion > 0,
                                     options.causticsMirrors, c.casters, c.details);
    if (!c.lamps.empty())
      c.rays += trace::causticLampCasters(c.bodies, c.lamps, lightBvh.emitters(), frame.eye, metre,
                                          sunlit ? budget / 10 * 3 : budget, dispersion > 0, options.causticsMirrors,
                                          c.casters, c.lampDetails);
    if (!c.rays)
      return;
    uint32_t first = 0;
    for (auto &caster : c.casters) {
      caster.rays[0] = first;
      first += caster.rays[1] * caster.rays[1];
    }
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
      need(c.frame, casterOffset + trace::causticCasterLimit * sizeof(trace::CausticCaster));
      need(c.landings, VkDeviceSize(std::max(c.rays, budget * 2)) * landingBytes);
      need(c.receivers, pixels * 16);
      VkDeviceSize texels = 0; // of the view's picture and the smaller ones (caustics.glsl causticLevels)
      for (uint32_t level = 0; level < 8; ++level) {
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
    for (size_t i = 0; i < 5; ++i)
      std::copy(window.planes[i].begin(), window.planes[i].end(), header.planes[i]);
    header.casters = c.frame->address + casterOffset;
    header.lamps = c.frame->address + sizeof(Header);
    header.unit[0] = unit;
    header.unit[1] = 1 / unit;
    header.unit[2] = float(c.lamps.size());
    header.unit[3] = sunlit ? 1.f : 0.f;
    header.landings = c.landings->address;
    header.receivers = c.receivers->address;
    header.light = c.light->address;
    header.cells = c.cells->address;
    c.upload.assign(casterOffset + c.casters.size() * sizeof(trace::CausticCaster), 0);
    std::memcpy(c.upload.data(), &header, sizeof(header));
    std::memcpy(c.upload.data() + sizeof(header), c.lamps.data(), c.lamps.size() * sizeof(trace::CausticLamp));
    std::memcpy(c.upload.data() + casterOffset, c.casters.data(), c.casters.size() * sizeof(trace::CausticCaster));
    c.pixels[0] = extent.width;
    c.pixels[1] = extent.height;
    frame.causticMap = c.frame->address;
  }

  // The rays, before any pass that is lit by them.
  void PathTracer::Gpu::recordCaustics(VkCommandBuffer command) {
    auto &c = caustics;
    if (!c.rays)
      return;
    gpu::GpuScope scope(command, "Caustics: rays");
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
