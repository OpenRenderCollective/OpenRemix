#include "pathtrace/gpu.h"

#include <cstring>

namespace remix {
  using namespace trace::detail;
  using Tile = trace::CausticTile;
  using Caustic = trace::InstanceInput::Caustic;

  namespace {
    // caustics.glsl CausticMap: this, then every tile's texels (packed halves:
    // the gain's three channels and the depth it lands at).
    struct MapTile {
      float center[4];   // w: the tile's half side
      float u[4], v[4];  // across the light; w: the body's radius, how round it is (below 0: caustics.glsl)
      uint32_t range[4]; // first surface, surfaces, history and updates (16 bits each), radius (float bits)
    };
    struct MapHeader {
      uint32_t counts[4]; // tiles, traced ones, rays a side, texels a side
      uint32_t work[Tile::updates];
      uint64_t sums = 0;
      float dispersion = 0;
      uint32_t mode = 0; // 1: glass reflects; from bit 8 on the filter's pass (caustic_trace.glsl causticFilter), from
                         // bit 16 on the first tiles' single sheets
      int32_t shifts[Tile::updates][2]; // the traced tiles' (caustic_trace.glsl), cleared here
      MapTile tiles[Tile::total];
    };
    // Then the update each tile's history last began at, which the passes keep.
    constexpr VkDeviceSize startBytes = 4 * Tile::total;
    static_assert(sizeof(MapTile) == 64 && sizeof(MapHeader) == 80 + 64 * Tile::total && Tile::updates == 4 &&
                  startBytes % 16 == 0 && Tile::limit == 16 && Tile::total == 24 && Tile::mirrorSize == 512);
    constexpr VkDeviceSize tileTexels = VkDeviceSize(Tile::size) * Tile::size;
    constexpr VkDeviceSize mirrorTexels = VkDeviceSize(Tile::mirrorSize) * Tile::mirrorSize;
    // A traced tile's sums, then every tile's counts of rays: both cleared. The
    // filter's passes go back and forth between the sums' place and a like one.
    constexpr VkDeviceSize sumBytes = mirrorTexels * 16; // (a glass body's tile is smaller)
    constexpr VkDeviceSize countBytes = mirrorTexels * 4;
    constexpr uint32_t filterPasses = 5;
  } // namespace

  // The sun's light through glass bodies (caustics.glsl): each of the bodies
  // that look largest has a tile across the sun's direction, holding the light
  // the body refracts onto what is behind it. Others are of all directions from
  // a body: the light it reflects, and what glass bends past its first tile.
  void PathTracer::Gpu::configureCaustics(Frame &frame, const TraceOptions &options) {
    auto &c = caustics;
    frame.causticMap = 0;
    frame.causticSuns = frame.causticLenses = 0;
    c.work.clear();
    c.header.clear();
    c.pending = false;
    const auto idle = [&] {
      for (auto &tile : c.tiles)
        tile = {};
    };
    const float *d = frame.direction;
    const float length = std::hypot(d[0], d[1], d[2]);
    bool sunlit = length > 0 && (frame.radiance[0] > 0 || frame.radiance[1] > 0 || frame.radiance[2] > 0);
    const bool lamps = options.causticsLamps && localIlluminationActive;
    if (!options.caustics || options.causticsStrength <= 0 || software || !(sunlit || lamps))
      return idle();
    const auto budget = trace::causticBudget(options.causticsQuality);
    // The static set is searched again only when it changes.
    const uint64_t generation = tables.staticGeneration();
    if (!generation || generation != c.staticGeneration) {
      c.staticGeneration = generation;
      c.statics.clear();
      for (const auto &input : tables.staticInputs())
        if (input.causticSurfaces)
          c.statics.push_back(input);
    }
    auto &candidates = c.candidates;
    candidates.clear();
    c.mirrors.clear();
    const auto add = [&](const trace::InstanceInput &input) {
      // A hollow sheet bends nothing, but shades: most by its outline.
      if (input.caustic == Caustic::Refracts || input.caustic == Caustic::Sheet)
        candidates.push_back(trace::causticCandidate(input));
      else if (sunlit && options.causticsMirrors) {
        c.mirrors.push_back(trace::causticCandidate(input));
        if (input.caustic != Caustic::Metal) // (glass reflects far less)
          c.mirrors.back().weight = .5f;
      }
    };
    for (const auto &input : c.statics)
      add(input);
    for (const auto &input : tables.dynamicInputs())
      if (input.causticSurfaces)
        add(input);
    if (candidates.empty() && c.mirrors.empty())
      return idle();
    if (sunlit && (!c.trace || !c.resolve) && !c.pipelineFailed) {
      try {
        createLightingPipelines({{trace::Stage::causticTrace, layout, &c.trace, false, false, false, false},
                                 {trace::Stage::causticResolve, layout, &c.resolve, false, false, false, false}});
      } catch (VkResult error) {
        // Still compiling in the background: retry on a later frame.
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (error != VK_NOT_READY)
          c.pipelineFailed = true;
      }
    }
    if (sunlit && (!c.trace || !c.resolve)) {
      c.pending = !c.pipelineFailed;
      sunlit = false;
      if (!lamps)
        return idle();
    }
    if (!c.map || !c.sums) {
      try {
        const auto usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        // (Those of all directions are kept twice: filtered, and as traced, with their rays' number.)
        const auto texels = tileTexels * Tile::limit + 3 * mirrorTexels * Tile::mirrorLimit;
        c.map = buffer(sizeof(MapHeader) + startBytes + texels * 8, usage);
        c.sums = buffer((2 * sumBytes + countBytes) * Tile::updates, usage);
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        c.map.reset();
        c.sums.reset();
        return idle();
      }
    }
    // Largest body and distance, in metres: a tile's texels are a hundredth
    // of its body, and farther ones are a few pixels.
    trace::selectCausticTiles(candidates, frame.eye, 4.f / options.sceneScale, 60.f / options.sceneScale,
                              std::span(c.tiles).first(Tile::limit), budget.bodies);
    // A round body's light stays behind it, but for the little it reflects; a
    // block or prism throws some past its tile. Without one its light is that
    // of an ordinary sheet.
    if (sunlit)
      for (auto &body : candidates)
        if ((options.causticsMirrors || (body.round < .3f && body.input->caustic != Caustic::Sheet)) &&
            std::any_of(c.tiles.begin(), c.tiles.begin() + Tile::limit, [&](const auto &tile) {
              return tile.used && tile.id == body.input->id && tile.sub == body.input->sub;
            }))
          body.weight = body.input->caustic == Caustic::Sheet ? .5f
                        : body.round < .3f                    ? .8f
                                                              : .35f,
          c.mirrors.push_back(body);
    if (!sunlit)
      c.mirrors.clear();
    trace::selectCausticTiles(c.mirrors, frame.eye, 4.f / options.sceneScale, 60.f / options.sceneScale,
                              std::span(c.tiles).subspan(Tile::limit), budget.mirrors);
    // (Without a sun its tiles lie anyhow: only the bodies count, for the lamps.)
    const float sun[3] = {sunlit ? d[0] / length : 0, sunlit ? d[1] / length : 0, sunlit ? d[2] / length : 1};
    // The sun has moved a twentieth of a degree since the tiles' history began.
    const float turned = std::hypot(sun[0] - c.sun[0], sun[1] - c.sun[1], sun[2] - c.sun[2]);
    const bool sunMoved = turned > 1e-3f;
    if (sunMoved)
      std::copy_n(sun, 3, c.sun);
    for (auto &tile : c.tiles) {
      if (!tile.used)
        continue;
      // The material's constants (its maps move freely: water in a glass).
      const auto &surface = tables.surface(tile.first);
      uint64_t look = scene::hashBytes(surface.pbr, sizeof(surface.pbr));
      look = scene::hashBytes(surface.tint, sizeof(surface.tint), look);
      look = scene::hashBytes(&options.causticsDispersion, sizeof(options.causticsDispersion), look);
      look = scene::hashBytes(&options.causticsMirrors, sizeof(options.causticsMirrors), look);
      if (sunMoved || look != tile.look)
        tile.samples = turned > .1f || !sunlit ? 0 : std::min(tile.samples, Tile::changedHistory);
      tile.look = look;
      if (!sunlit)
        tile.samples = 0;
    }
    if (sunlit)
      c.work = trace::causticUpdates(c.tiles, budget);
    if (std::none_of(c.tiles.begin(), c.tiles.end(), [](const auto &tile) { return tile.used; }))
      return;
    MapHeader header = {};
    header.counts[0] = Tile::total;
    header.counts[1] = uint32_t(c.work.size());
    header.counts[2] = c.grid = trace::causticGrid(c.tiles, c.work, budget);
    header.counts[3] = Tile::size;
    header.sums = c.sums->address;
    header.mode = options.causticsMirrors ? 1 : 0;
    header.dispersion = std::clamp(options.causticsDispersion, 0.f, 1.f);
    const float axis[3] = {0, std::abs(sun[2]) < .999f ? 0.f : 1.f, std::abs(sun[2]) < .999f ? 1.f : 0.f};
    float u[3] = {axis[1] * sun[2] - axis[2] * sun[1], axis[2] * sun[0] - axis[0] * sun[2],
                  axis[0] * sun[1] - axis[1] * sun[0]};
    const float scale = 1 / std::hypot(u[0], u[1], u[2]);
    for (float &x : u)
      x *= scale;
    const float v[3] = {sun[1] * u[2] - sun[2] * u[1], sun[2] * u[0] - sun[0] * u[2], sun[0] * u[1] - sun[1] * u[0]};
    for (size_t i = 0; i < c.tiles.size(); ++i) {
      const auto &tile = c.tiles[i];
      // A tile no pass has written yet holds nothing: its body still lets the
      // sun through as an ordinary sheet (no bit of causticSuns).
      const bool traced = std::find(c.work.begin(), c.work.end(), uint32_t(i)) != c.work.end();
      if (!tile.used)
        continue;
      if (tile.samples || traced)
        frame.causticSuns |= 1u << i;
      if (i < Tile::limit && tile.kind == Caustic::Sheet)
        header.mode |= 1u << (16 + i);
      if (lamps && i < Tile::limit)
        frame.causticLenses |= 1u << i;
      auto &out = header.tiles[i];
      std::copy_n(tile.center.data(), 3, out.center);
      std::copy_n(u, 3, out.u);
      std::copy_n(v, 3, out.v);
      out.u[3] = tile.radius;
      out.v[3] = i < Tile::limit ? tile.round
                                 : -1.f - float((uint32_t(tile.kind) + 3) % 4); // metal -1, sheet -2, pane -3, solid -4
      out.center[3] = tile.radius * Tile::reach;
      out.range[0] = tile.first;
      out.range[1] = tile.count;
      out.range[2] = std::min(tile.samples, Tile::history - 1) | (tile.traced & 0xffff) << 16;
      std::memcpy(&out.range[3], &tile.radius, 4);
    }
    ++c.frames;
    for (size_t i = 0; i < c.work.size(); ++i) {
      auto &tile = c.tiles[c.work[i]];
      header.work[i] = c.work[i];
      tile.samples = std::min(tile.samples + 1, Tile::history);
      ++tile.traced;
      tile.updated = c.frames;
    }
    c.pending |= sunlit && std::any_of(c.tiles.begin(), c.tiles.end(),
                                       [](const auto &tile) { return tile.used && tile.samples < Tile::history; });
    c.header.resize(sizeof(header));
    std::memcpy(c.header.data(), &header, sizeof(header));
    frame.causticMap = c.map->address;
  }

  // Before any pass that is lit by the sun.
  void PathTracer::Gpu::recordCaustics(VkCommandBuffer command) {
    auto &c = caustics;
    if (c.header.empty())
      return;
    gpu::GpuScope scope(command, "Caustics: the sun through glass and off metal");
    // Last frame's lighting has read the map before it is written.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdUpdateBuffer(command, c.map->handle, 0, c.header.size(), c.header.data());
    if (!c.work.empty()) {
      vkCmdFillBuffer(command, c.sums->handle, 0, sumBytes * c.work.size(), 0);
      vkCmdFillBuffer(command, c.sums->handle, sumBytes * Tile::updates, countBytes * c.work.size(), 0);
    }
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    if (c.work.empty())
      return;
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    bindTrace(command, c.trace, layout, defaultFeatures);
    vkCmdDispatch(command, uint32_t(c.work.size()) * c.grid * c.grid / 64, 1, 1);
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    bindTrace(command, c.resolve, layout, defaultFeatures);
    vkCmdDispatch(command, uint32_t(c.work.size() * mirrorTexels / 64), 1, 1);
    // Where few rays landed in the tiles of all directions, over ever more of
    // the texels around.
    if (std::any_of(c.work.begin(), c.work.end(), [](uint32_t i) { return i >= Tile::limit; }))
      for (uint32_t pass = 1; pass <= filterPasses; ++pass) {
        MapHeader header;
        std::memcpy(&header, c.header.data(), sizeof(header));
        const uint32_t mode = header.mode | pass << 8;
        barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdUpdateBuffer(command, c.map->handle, offsetof(MapHeader, mode), sizeof(mode), &mode);
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdDispatch(command, uint32_t(c.work.size() * mirrorTexels / 64), 1, 1);
      }
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
  }
} // namespace remix
