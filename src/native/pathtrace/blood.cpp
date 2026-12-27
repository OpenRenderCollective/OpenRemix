#include "pathtrace/gpu.h"
#include "runtime/pipelines.h"

#include <cmath>
#include <cstring>

namespace remix {
  using namespace trace::detail;

  // Blood on the scene's surfaces (TraceOptions::blood; the tiles are
  // scene/blood.h's, the simulation is blood.comp). Each tile's cells live in
  // a buffer; what they look like is written to a buffer of texels and copied
  // into the tile's textures, which the tracer samples as any other decal's.
  namespace {
    constexpr uint32_t side = scene::bloodSide, levels = scene::bloodLevels;
    constexpr VkDeviceSize cellBytes = (VkDeviceSize(side) * side + side) * 4 * 2; // and the walls' gutters
    constexpr VkDeviceSize colourCount = 349440, surfaceCount = 87360;             // blood.comp
    static_assert(side == 256 && levels == 6 && scene::bloodPainted == 512);
    constexpr VkDeviceSize texelBytes = ((colourCount + surfaceCount) * 4 + 255) & ~VkDeviceSize(255);
    constexpr uint32_t batch = 16;                                                   // tiles whose texels fit at once
    // Blood runs for as long as any of it moves (stillSeconds without: it lies),
    // at most runSeconds. Its tiles step and are painted anew every quickTurn
    // seconds, and quietTurn past quickSeconds after they were struck, with as
    // many steps as those are 60ths.
    constexpr double runSeconds = 90, stillSeconds = 1.2, quickSeconds = 4, settledSeconds = 1.5;
    // A frame takes this many steps of tiles, one each of a group's that is due
    // whatever their number, and paints this many: past that the blood is slower.
    constexpr uint32_t mostSteps = 96, mostPaints = 24;
    constexpr double quickTurn = 1 / 30.0, quietTurn = 1 / 15.0;

    struct Job { // blood.comp
      uint64_t cells, beside[4], texels, stamps, feeds, reports;
      uint32_t first, count;
      float motion[4], look[4], thin[4], deep[4];
      uint32_t state[4];
      float grain[4], foot[4];
    };
    static_assert(sizeof(Job) == 192);
    struct Feed { // blood.comp
      uint64_t cells;
      uint32_t state, pad;
      float column[4], off[4];
    };
    static_assert(sizeof(Feed) == 48);
    struct Report { // blood.comp
      uint32_t moved = 0, wants = 0, low = ~0u, high = 0;
    };
    struct FlierHeader {
      float gravity[3], now;
    };
  } // namespace

  bool PathTracer::Gpu::bloodPipeline() {
    auto &b = blood;
    if (b.simulate || b.failed)
      return b.simulate != VK_NULL_HANDLE;
    try {
      if (!b.layout) {
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
        const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .pushConstantRangeCount = 1,
                                                 .pPushConstantRanges = &range};
        check(pipeline::createPipelineLayout(device, &info, nullptr, &b.layout));
      }
      createLightingPipelines({{trace::Stage::blood, b.layout, &b.simulate, false, false, false, false}});
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      if (error != VK_NOT_READY) // (still compiling: later)
        b.failed = true;
    }
    return b.simulate != VK_NULL_HANDLE;
  }

  // Before the frame's meshes are placed: the drops in the air.
  void PathTracer::Gpu::prepareBlood(VkCommandBuffer command) {
    auto &b = blood;
    if (!b.wanted.fliers)
      return;
    const auto &fliers = *b.wanted.fliers;
    std::vector<uint8_t> bytes(sizeof(FlierHeader) + fliers.size() * sizeof(scene::BloodFlier));
    FlierHeader header;
    std::copy_n(b.wanted.gravity, 3, header.gravity);
    header.now = float(b.wanted.now);
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), fliers.data(), fliers.size() * sizeof(scene::BloodFlier));
    if (b.fliers)
      retiredBuffers.push_back(std::move(b.fliers));
    b.fliers = upload(command, bytes.data(), bytes.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  }

  // This slot's frame is done: what it found of the blood.
  void PathTracer::Gpu::completeBlood() {
    auto &b = blood;
    if (b.reported.empty())
      return;
    std::vector<Report> found(b.reported.size());
    void *mapped = nullptr;
    check(vkMapMemory(device, b.reports->memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    const VkMappedMemoryRange range{
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b.reports->memory, .size = VK_WHOLE_SIZE};
    const auto result = vkInvalidateMappedMemoryRanges(device, 1, &range);
    if (result == VK_SUCCESS)
      std::memcpy(found.data(), mapped, found.size() * sizeof(Report));
    vkUnmapMemory(device, b.reports->memory);
    check(result);
    std::vector<scene::BloodReport> reports;
    for (size_t i = 0; i < found.size(); ++i)
      if (found[i].moved || found[i].wants)
        reports.push_back({b.reported[i], found[i].moved, found[i].wants, found[i].low, found[i].high});
    b.reported.clear();
    if (!reports.empty())
      bloodPatches.report(reports);
  }

  void PathTracer::Gpu::recordBlood(VkCommandBuffer command, const TraceOptions &options,
                                    const RasterRenderer &resources) {
    auto &b = blood;
    const auto &wanted = b.wanted;
    std::erase_if(b.tiles, [&](auto &tile) {
      const bool gone = std::none_of(wanted.tiles.begin(), wanted.tiles.end(),
                                     [&](const scene::BloodTile &t) { return t.serial == tile.first; });
      if (gone && tile.second.cells)
        retiredBuffers.push_back(std::move(tile.second.cells));
      return gone;
    });
    if (wanted.tiles.empty() || options.accumulate || !bloodPipeline())
      return;
    const double now = wanted.now, dry = std::max(double(options.bloodDrySeconds), 1.0);
    struct Work {
      const scene::BloodTile *tile;
      Gpu::Blood::Tile *state;
      std::vector<scene::BloodStamp> stamps;
      bool runs = false, goes = false, flows = false, paints = false; // goes: steps now; flows: and runs
      uint32_t steps = 0;
      size_t texels = 0; // among those painted
    };
    std::vector<Work> work;
    std::unordered_map<uint64_t, size_t> bySerial;
    for (const auto &tile : wanted.tiles) {
      auto &state = b.tiles[tile.serial];
      bySerial[tile.serial] = work.size();
      work.push_back({&tile, &state, {}});
    }
    uint64_t last = b.taken;
    for (const auto &landing : wanted.landings) {
      if (landing.number <= b.taken)
        continue;
      last = std::max(last, landing.number);
      if (const auto found = bySerial.find(landing.tile); found != bySerial.end())
        work[found->second].stamps.push_back(landing.stamp);
    }
    // Which run: those struck lately, and what lies beside them.
    std::vector<bool> lively(work.size());
    for (size_t i = 0; i < work.size(); ++i) {
      const auto &t = *work[i].tile;
      lively[i] = !work[i].stamps.empty() ||
                  (t.settled ? now - t.struck < settledSeconds
                             : now - std::max(t.struck, t.stirred) < stillSeconds && now - t.struck < runSeconds);
    }
    // Tiles that blood may pass between step alike (each reads the others').
    struct Group {
      double struck = -1e30, since = 0;
      bool settles = false, turn = false, runs = false, waits = false;
      uint32_t steps = 1, tiles = 0;
    };
    std::unordered_map<uint64_t, Group> groups;
    for (const auto &w : work) {
      auto &group = groups[w.tile->group];
      group.struck = std::max(group.struck, w.tile->struck);
      group.settles |= w.tile->settled && now - w.tile->struck < settledSeconds;
    }
    for (auto &[id, group] : groups) {
      const auto ran = b.ran.find(id);
      group.turn = group.settles || ran == b.ran.end() ||
                   now - ran->second > (now - group.struck < quickSeconds ? quickTurn : quietTurn) - .002;
    }
    std::vector<size_t> active;
    for (size_t i = 0; i < work.size(); ++i) {
      auto &w = work[i];
      const auto &t = *w.tile;
      w.runs = lively[i];
      for (uint64_t beside : t.beside)
        if (const auto found = bySerial.find(beside); beside && found != bySerial.end())
          w.runs = w.runs || lively[found->second];
      for (const auto &feed : t.feeds)
        if (const auto found = bySerial.find(feed.tile); found != bySerial.end())
          w.runs = w.runs || lively[found->second];
      const double dries = t.settled ? settledSeconds : std::min(dry * 2 + 1 + std::max(t.stirred - t.struck, 0.0), 600.0);
      const bool drying = now - t.struck < dries;
      auto &group = groups[t.group];
      w.goes = (w.runs && group.turn) || t.fade != w.state->fade || t.torn != w.state->torn ||
               (drying && now - w.state->looked > .4) || (!drying && w.state->looked < t.struck + dries);
      // Blood passes between tiles only as all of their group step: one that
      // stepped alone would take what the next never lost.
      w.flows = w.runs && group.turn;
      group.tiles += w.goes;
      group.runs |= w.flows;
    }
    std::erase_if(b.ran, [&](const auto &g) { return !groups.contains(g.first); });
    // Those that waited longest first, until the frame has had its share.
    std::vector<uint64_t> due;
    for (const auto &[id, group] : groups)
      if (group.runs)
        due.push_back(id);
    std::sort(due.begin(), due.end(), [&](uint64_t x, uint64_t y) { return b.ran[x] != b.ran[y] ? b.ran[x] < b.ran[y] : x < y; });
    uint32_t left = mostSteps;
    for (uint64_t id : due) {
      auto &group = groups[id];
      if (!left) {
        group.waits = true;
        continue;
      }
      auto &ran = b.ran[id];
      group.since = std::clamp(now - ran, .001, .15);
      ran = now;
      group.steps = std::clamp(group.settles ? 8u : uint32_t(std::ceil(group.since * 60 - .05)), 1u,
                               std::clamp(left / group.tiles, 1u, 8u));
      group.since = std::min(group.since, group.steps / 30.0);
      left -= std::min(left, group.steps * group.tiles);
    }
    std::vector<size_t> stale;
    for (size_t i = 0; i < work.size(); ++i) {
      auto &w = work[i];
      if (groups[w.tile->group].waits)
        w.goes = w.flows = false;
      w.state->stale |= w.goes || !w.stamps.empty(); // (drops that land between turns are only stamped in)
      if (w.state->stale)
        stale.push_back(i);
    }
    std::sort(stale.begin(), stale.end(), [&](size_t x, size_t y) {
      const double p = work[x].state->painted, q = work[y].state->painted;
      return p != q ? p < q : x < y;
    });
    for (size_t n = 0; n < stale.size(); ++n) {
      auto &w = work[stale[n]];
      w.paints = n < mostPaints && (w.goes || now - w.state->painted > quickTurn);
    }
    for (size_t i = 0; i < work.size(); ++i)
      if (work[i].goes || work[i].paints || !work[i].stamps.empty())
        active.push_back(i);
    if (active.empty()) {
      b.taken = last;
      bloodPatches.taken.store(last, std::memory_order_release);
      return;
    }
    gpu::GpuScope scope(command, "Blood");
    ++b.changes;
    // New tiles, clean.
    bool filled = false;
    try {
      for (size_t i = 0; i < work.size(); ++i)
        if (!work[i].state->cells) {
          work[i].state->cells =
              buffer(cellBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
          vkCmdFillBuffer(command, work[i].state->cells->handle, 0, VK_WHOLE_SIZE, 0);
          filled = true;
        }
      if (!b.texels)
        b.texels = buffer(texelBytes * batch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      b.failed = true; // no memory for it
      b.simulate = VK_NULL_HANDLE;
      return;
    }
    std::vector<scene::BloodStamp> stamps;
    std::vector<Job> jobs;
    std::vector<Feed> feeds;
    std::vector<size_t> firstFeed, painted; // painted: which of `active`
    uint32_t most = 1;
    for (size_t n = 0; n < active.size(); ++n) {
      auto &w = work[active[n]];
      const auto &t = *w.tile;
      auto &state = *w.state;
      Job job = {};
      job.cells = state.cells->address;
      const auto &group = groups[t.group];
      w.steps = w.goes ? group.steps : 0;
      most = std::max(most, w.steps);
      const double since = state.looked > 0 ? std::min(now - state.looked, 5.0) : 1 / 60.0;
      const double stepSeconds = t.settled && w.runs ? 1 / 60.0 : (w.flows ? group.since : since) / group.steps;
      firstFeed.push_back(feeds.size());
      for (const auto &feed : t.feeds)
        if (const auto found = bySerial.find(feed.tile); found != bySerial.end()) {
          const auto &other = work[found->second];
          Feed f = {other.state->cells->address, other.state->which | uint32_t(other.flows) << 1, 0, {}, {}};
          std::copy_n(feed.column, 3, f.column);
          std::copy_n(feed.off, 3, f.off);
          feeds.push_back(f);
          ++job.state[2];
        }
      job.state[1] |= t.torn << 8;
      job.state[3] = t.seed;
      std::copy_n(t.grain, 4, job.grain);
      std::copy_n(t.foot, 4, job.foot);
      job.look[3] = t.canvas ? 1.f : 0.f;
      for (int k = 0; k < 4; ++k)
        if (const auto found = bySerial.find(t.beside[k]); t.beside[k] && found != bySerial.end()) {
          const auto &other = work[found->second];
          job.beside[k] = other.state->cells->address;
          job.state[1] |= other.state->which << k | uint32_t(other.goes) << (k + 4);
        }
      if (w.paints) {
        w.texels = painted.size();
        painted.push_back(n);
        job.texels = b.texels->address + texelBytes * (w.texels % batch);
      }
      job.first = uint32_t(stamps.size());
      job.count = uint32_t(w.stamps.size());
      stamps.insert(stamps.end(), w.stamps.begin(), w.stamps.end());
      std::copy_n(t.down, 2, job.motion);
      job.motion[2] = float(stepSeconds);
      // (.45 to about 1.5 of thickness: the thick parts take `dry` seconds.)
      job.motion[3] = float((t.settled && w.runs ? 12.0 / settledSeconds : 1.0) / dry * (t.settled ? dry / 10 : 1.0));
      job.look[0] = t.fade;
      job.look[1] = t.millimetres;
      job.look[2] = w.flows && options.bloodRun ? 1.f : 0.f;
      std::copy_n(t.thin, 3, job.thin);
      std::copy_n(t.deep, 3, job.deep);
      job.state[0] = state.which;
      jobs.push_back(job);
    }
    if (stamps.empty())
      stamps.emplace_back();
    std::shared_ptr<Buffer> stampBuffer =
        upload(command, stamps.data(), stamps.size() * sizeof(stamps[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    if (feeds.empty())
      feeds.emplace_back();
    std::shared_ptr<Buffer> feedBuffer =
        upload(command, feeds.data(), feeds.size() * sizeof(Feed), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    const std::vector<Report> blank(jobs.size());
    std::shared_ptr<Buffer> reportBuffer =
        upload(command, blank.data(), blank.size() * sizeof(Report),
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    for (size_t n = 0; n < jobs.size(); ++n) {
      jobs[n].stamps = stampBuffer->address;
      jobs[n].feeds = feedBuffer->address + firstFeed[n] * sizeof(Feed);
      jobs[n].reports = reportBuffer->address;
    }
    std::shared_ptr<Buffer> jobBuffer =
        upload(command, jobs.data(), jobs.size() * sizeof(jobs[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    retiredBuffers.push_back(stampBuffer);
    retiredBuffers.push_back(jobBuffer);
    retiredBuffers.push_back(feedBuffer);
    retiredBuffers.push_back(reportBuffer);
    (void)filled;
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, b.simulate);
    const auto run = [&](size_t index, uint32_t pass, uint32_t step, uint32_t groups, uint32_t kind = 0) {
      const struct {
        VkDeviceAddress jobs;
        uint32_t index, pass, step, kind;
      } push = {jobBuffer->address, uint32_t(index), pass, step, kind};
      vkCmdPushConstants(command, b.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(command, groups, groups, 1);
    };
    const auto settle = [&] {
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    for (size_t n = 0; n < active.size(); ++n)
      if (jobs[n].count)
        run(n, 0, 0, side / 8);
    for (uint32_t step = 0; step < most; ++step) {
      settle();
      for (size_t n = 0; n < active.size(); ++n)
        if (step < work[active[n]].steps)
          run(n, 1, step, side / 8, b.ticks);
      ++b.ticks;
    }
    for (size_t first = 0; first < painted.size(); first += batch) {
      const size_t end = std::min(painted.size(), first + batch);
      if (first) // the last batch's texels have been copied
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      settle();
      for (size_t n = first; n < end; ++n)
        for (uint32_t kind : {0u, 1u}) // (the state the last step wrote)
          run(painted[n], 2, work[active[painted[n]]].steps, (scene::bloodPainted >> kind) / 8, kind);
      for (uint32_t level = 1; level < levels; ++level) {
        settle();
        for (size_t n = first; n < end; ++n)
          for (uint32_t kind : {0u, 1u})
            run(painted[n], 3, level, std::max((scene::bloodPainted >> kind) >> level, 8u) / 8, kind);
      }
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_READ_BIT);
      std::vector<VkImageMemoryBarrier> images;
      struct Copy {
        VkImage image;
        VkDeviceSize offset;
        uint32_t side;
      };
      std::vector<Copy> copies;
      for (size_t n = first; n < end; ++n) {
        const auto &t = *work[active[painted[n]]].tile;
        const VkImage colour = resources.textureImage(t.colour.get()),
                      surface = resources.textureImage(t.surface.get());
        if (!colour || !surface)
          continue; // not drawn yet
        auto &shown = *work[active[painted[n]]].state;
        shown.baked = true;
        shown.stale = false;
        shown.painted = now;
        copies.push_back({colour, texelBytes * (n % batch), scene::bloodPainted});
        copies.push_back({surface, texelBytes * (n % batch) + colourCount * 4, side});
      }
      for (const auto &[image, offset, wide] : copies)
        images.push_back({.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
                          .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                          .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                          .image = image,
                          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}});
      if (images.empty())
        continue;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                           0, nullptr, uint32_t(images.size()), images.data());
      for (const auto &[image, offset, wide] : copies) {
        std::array<VkBufferImageCopy, levels> regions{};
        VkDeviceSize at = offset;
        for (uint32_t level = 0; level < levels; ++level) {
          regions[level] = {.bufferOffset = at,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1},
                            .imageExtent = {wide >> level, wide >> level, 1}};
          at += VkDeviceSize(wide >> level) * (wide >> level) * 4;
        }
        vkCmdCopyBufferToImage(command, b.texels->handle, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels,
                               regions.data());
      }
      for (auto &image : images) {
        image.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        image.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        image.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        image.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                           0, nullptr, uint32_t(images.size()), images.data());
    }
    // What became of it, for the CPU once this frame is done.
    const VkDeviceSize reportBytes = jobs.size() * sizeof(Report);
    if (!b.reports || b.reports->size < reportBytes) {
      if (b.reports)
        retiredBuffers.push_back(std::move(b.reports));
      b.reports = buffer(std::max<VkDeviceSize>(reportBytes, 4096), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    }
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy copy{0, 0, reportBytes};
    vkCmdCopyBuffer(command, reportBuffer->handle, b.reports->handle, 1, &copy);
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            VK_ACCESS_HOST_READ_BIT);
    b.reported.clear();
    for (size_t i : active)
      b.reported.push_back(work[i].tile->serial);
    for (size_t i : active) {
      auto &state = *work[i].state;
      if (!work[i].goes)
        continue;
      state.which ^= work[i].steps & 1;
      state.looked = now;
      state.fade = work[i].tile->fade;
      state.torn = work[i].tile->torn;
    }
    b.taken = last;
    bloodPatches.taken.store(last, std::memory_order_release);
  }
} // namespace remix
