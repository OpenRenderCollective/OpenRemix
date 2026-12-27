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
    constexpr VkDeviceSize cellBytes = VkDeviceSize(side) * side * 4 * 2;
    constexpr VkDeviceSize texelCount = 87360; // blood.comp
    static_assert(side == 256 && levels == 6);
    constexpr VkDeviceSize texelBytes = (texelCount * 8 + 255) & ~VkDeviceSize(255); // two textures
    constexpr uint32_t batch = 16;                                                   // tiles whose texels fit at once
    // Blood runs for runSeconds after it was struck; past quickSeconds slowly,
    // and its tiles take turns, one frame in `turns`.
    constexpr double runSeconds = 22, quickSeconds = 4, settledSeconds = 1.5;
    constexpr uint64_t turns = 4;

    struct Job { // blood.comp
      uint64_t cells, beside[4], texels, stamps;
      uint32_t first, count;
      float motion[4], look[4], thin[4], deep[4];
      uint32_t state[4];
    };
    static_assert(sizeof(Job) == 144);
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
      bool runs = false, bakes = false;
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
    bool settling = false;
    for (size_t i = 0; i < work.size(); ++i) {
      const auto &t = *work[i].tile;
      lively[i] = now - t.struck < (t.settled ? settledSeconds : runSeconds) || !work[i].stamps.empty();
      settling |= lively[i] && t.settled;
    }
    double elapsed = b.time > 0 ? std::clamp(now - b.time, 0.0, 1 / 15.0) : 1 / 60.0;
    b.time = now;
    ++b.frames;
    const uint32_t steps = settling ? 8u : std::clamp(uint32_t(std::ceil(elapsed * 60 - .05)), 1u, 4u);
    std::vector<size_t> active;
    for (size_t i = 0; i < work.size(); ++i) {
      auto &w = work[i];
      const auto &t = *w.tile;
      w.runs = lively[i];
      for (uint64_t beside : t.beside)
        if (const auto found = bySerial.find(beside); beside && found != bySerial.end())
          w.runs = w.runs || lively[found->second];
      const double dries = t.settled ? settledSeconds : dry * 2 + 1;
      const bool drying = now - t.struck < dries;
      const bool turn = t.settled || now - t.struck < quickSeconds || (t.serial + b.frames) % turns == 0;
      w.bakes = (w.runs && turn) || !w.stamps.empty() || t.fade != w.state->fade || !w.state->baked ||
                (drying && now - w.state->looked > .4) || (!drying && w.state->looked < t.struck + dries);
      if (w.bakes)
        active.push_back(i);
    }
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
    for (size_t n = 0; n < active.size(); ++n) {
      auto &w = work[active[n]];
      const auto &t = *w.tile;
      auto &state = *w.state;
      Job job = {};
      job.cells = state.cells->address;
      const double since = state.looked > 0 ? std::min(now - state.looked, 5.0) : elapsed;
      const double stepSeconds = t.settled && w.runs ? 1 / 60.0 : (w.runs ? std::min(since, .15) : since) / steps;
      for (int k = 0; k < 4; ++k)
        if (const auto found = bySerial.find(t.beside[k]); t.beside[k] && found != bySerial.end()) {
          const auto &other = work[found->second];
          job.beside[k] = other.state->cells->address;
          job.state[1] |= other.state->which << k | uint32_t(other.bakes) << (k + 4);
        }
      job.texels = b.texels->address + texelBytes * (n % batch);
      job.first = uint32_t(stamps.size());
      job.count = uint32_t(w.stamps.size());
      stamps.insert(stamps.end(), w.stamps.begin(), w.stamps.end());
      std::copy_n(t.down, 2, job.motion);
      job.motion[2] = float(stepSeconds);
      // (.45 to about 1.5 of thickness: the thick parts take `dry` seconds.)
      job.motion[3] = float((t.settled && w.runs ? 12.0 / settledSeconds : 1.0) / dry * (t.settled ? dry / 10 : 1.0));
      job.look[0] = t.fade;
      job.look[1] = wanted.millimetres;
      job.look[2] = w.runs && options.bloodRun ? 1.f : 0.f;
      std::copy_n(t.thin, 3, job.thin);
      std::copy_n(t.deep, 3, job.deep);
      job.state[0] = state.which;
      jobs.push_back(job);
    }
    if (stamps.empty())
      stamps.emplace_back();
    std::shared_ptr<Buffer> stampBuffer =
        upload(command, stamps.data(), stamps.size() * sizeof(stamps[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    for (auto &job : jobs)
      job.stamps = stampBuffer->address;
    std::shared_ptr<Buffer> jobBuffer =
        upload(command, jobs.data(), jobs.size() * sizeof(jobs[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    retiredBuffers.push_back(stampBuffer);
    retiredBuffers.push_back(jobBuffer);
    (void)filled;
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, b.simulate);
    const auto run = [&](size_t index, uint32_t pass, uint32_t step, uint32_t groups) {
      const struct {
        VkDeviceAddress jobs;
        uint32_t index, pass, step, pad;
      } push = {jobBuffer->address, uint32_t(index), pass, step, 0};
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
    for (uint32_t step = 0; step < steps; ++step) {
      settle();
      for (size_t n = 0; n < active.size(); ++n)
        run(n, 1, step, side / 8);
    }
    for (size_t first = 0; first < active.size(); first += batch) {
      const size_t end = std::min(active.size(), first + batch);
      if (first) // the last batch's texels have been copied
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      settle();
      for (size_t n = first; n < end; ++n)
        run(n, 2, steps, side / 8); // (the state the last step wrote)
      for (uint32_t level = 1; level < levels; ++level) {
        settle();
        for (size_t n = first; n < end; ++n)
          run(n, 3, level, std::max(side >> level, 8u) / 8);
      }
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_READ_BIT);
      std::vector<VkImageMemoryBarrier> images;
      std::vector<std::pair<VkImage, VkDeviceSize>> copies;
      for (size_t n = first; n < end; ++n) {
        const auto &t = *work[active[n]].tile;
        const VkImage colour = resources.textureImage(t.colour.get()),
                      surface = resources.textureImage(t.surface.get());
        if (!colour || !surface)
          continue; // not drawn yet
        work[active[n]].state->baked = true;
        copies.push_back({colour, texelBytes * (n % batch)});
        copies.push_back({surface, texelBytes * (n % batch) + texelCount * 4});
      }
      for (const auto &[image, offset] : copies)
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
      for (const auto &[image, offset] : copies) {
        std::array<VkBufferImageCopy, levels> regions{};
        VkDeviceSize at = offset;
        for (uint32_t level = 0; level < levels; ++level) {
          regions[level] = {.bufferOffset = at,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1},
                            .imageExtent = {side >> level, side >> level, 1}};
          at += VkDeviceSize(side >> level) * (side >> level) * 4;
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
    for (size_t i : active) {
      auto &state = *work[i].state;
      state.which ^= steps & 1;
      state.looked = now;
      state.fade = work[i].tile->fade;
    }
    b.taken = last;
    bloodPatches.taken.store(last, std::memory_order_release);
  }
} // namespace remix
