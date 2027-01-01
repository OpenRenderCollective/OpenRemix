#include "pathtrace/block_costs.h"
#include "pathtrace/gpu.h"

namespace remix {
  using namespace trace::detail;

  // Presampled light pools (regir.glsl): two cell tables (this frame's
  // registrations, last frame's cells being presampled and looked up) and the
  // slot pool. Pools are redrawn every frame from the current light tree, so
  // moving lights and rebuilt trees need no invalidation. With the light grid
  // the cells keep lists of lamps instead, in one table from frame to frame.
  void PathTracer::Gpu::configureRegir(Frame &frame, const TraceOptions &options) {
    auto &r = regir;
    frame.regirRead = frame.regirWrite = frame.regirSlots = 0;
    std::fill_n(frame.regirConfig, 4, 0u);
    std::fill_n(frame.lightGrid, 2, 0u);
    if (options.regir && !r.presample && !r.pipelineFailed) {
      try {
        createLightingPipelines({{trace::Stage::regirPresample, layout, &r.presample, false, false, false, false}});
      } catch (VkResult error) {
        // Still compiling in the background: retry on a later frame.
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (error != VK_NOT_READY)
          r.pipelineFailed = true;
      }
    }
    r.active = options.regir && r.presample && localIlluminationActive && lightBvh.nodes().size() > 1;
    // (A list's leaves have 24 bits.)
    const bool lamps = r.active && options.regirGrid && lightGridBuffer && lightBvh.nodes().size() < 0xffffffu;
    if (r.active && !(lamps ? r.lists : r.pool)) {
      try {
        const auto usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (lamps) {
          r.readback = buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
          r.table = buffer(VkDeviceSize(Regir::capacity) * 20 + 16, usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
          r.lists = buffer(VkDeviceSize(Regir::capacity) * Regir::lampSlots * 12, usage);
        } else {
          r.cells[0] = buffer(VkDeviceSize(Regir::capacity) * 16, usage);
          r.cells[1] = buffer(VkDeviceSize(Regir::capacity) * 16, usage);
          r.pool = buffer(VkDeviceSize(Regir::capacity) * Regir::slots * 8, usage);
        }
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (lamps) {
          r.table.reset();
          r.lists.reset();
        } else {
          r.cells[0].reset();
          r.cells[1].reset();
          r.pool.reset();
        }
        r.active = false;
      }
    }
    if (!r.active || r.lamps != lamps)
      r.valid = false;
    r.lamps = lamps;
    trace::g_lightCellState.active = r.active && lamps;
    if (!r.active)
      return;
    if (lamps) {
      frame.regirRead = r.table->address;
      frame.regirWrite = r.moved ? r.moved->address : 0;
      frame.regirSlots = r.lists->address;
    } else {
      r.writeIndex ^= 1;
      frame.regirWrite = r.cells[r.writeIndex]->address;
      frame.regirRead = r.valid ? r.cells[r.writeIndex ^ 1]->address : 0;
      frame.regirSlots = r.pool->address;
    }
    frame.regirConfig[0] = Regir::capacity;
    frame.regirConfig[1] = lamps ? Regir::lampSlots : Regir::slots;
    const float scale = options.sceneScale / std::max(options.regirCellSize, .01f);
    std::memcpy(&frame.regirConfig[2], &scale, 4);
    frame.regirConfig[3] = 1 | uint32_t(lamps) << 1 | std::min(options.regirPrimary, 32u) << 8;
    const uint64_t grid = lamps ? lightGridBuffer->address : 0;
    frame.lightGrid[0] = uint32_t(grid);
    frame.lightGrid[1] = uint32_t(grid >> 32);
  }

  // Built again when the hierarchy's leaves changed, and only while the pools
  // read it. Recorded with the lights' own uploads, before their barrier.
  void PathTracer::Gpu::updateLightGrid(VkCommandBuffer command, const TraceOptions &options) {
    // Frames in flight may still read the old one (as rendering.cpp retireBuffer).
    const auto retireBuffer = [&](std::unique_ptr<Buffer> &out) {
      if (out)
        retiredBuffers.push_back(std::move(out));
    };
    // The lists' leaves in a hierarchy built anew: for this one frame.
    retireBuffer(regir.moved);
    if (regir.builds != lightBvh.builds && options.regir && options.regirGrid) {
      const std::vector<uint32_t> *leaves = lightBvh.leafRemap(regir.builds);
      std::vector<uint32_t> words(1, leaves ? uint32_t(leaves->size()) : 0u);
      if (leaves)
        words.insert(words.end(), leaves->begin(), leaves->end());
      if (deviceLocalScene)
        regir.moved = upload(command, words.data(), words.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      else
        hostBuffer(regir.moved, words.data(), words.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    }
    regir.builds = lightBvh.builds;
    if (!options.regir || !options.regirGrid || lightBvh.nodes().size() <= 1) {
      retireBuffer(lightGridBuffer);
      lightGridInstance = 0;
      return;
    }
    if (lightGridBuffer && lightGridBuffer->host != deviceLocalScene && lightGridInstance == lightBvh.instance() &&
        lightGridGeneration == lightBvh.generation && lightGridScale == options.sceneScale)
      return;
    retireBuffer(lightGridBuffer);
    lightGridInstance = lightBvh.instance();
    lightGridGeneration = lightBvh.generation;
    lightGridScale = options.sceneScale;
    if (!lightGrid.build(lightBvh.nodes(), options.sceneScale > 0 ? 1 / options.sceneScale : 1))
      return;
    const size_t size = lightGrid.words().size() * 4;
    if (deviceLocalScene)
      lightGridBuffer = upload(command, lightGrid.words().data(), size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    else
      hostBuffer(lightGridBuffer, lightGrid.words().data(), size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  }

  // The counters of a frame that is done (regir.glsl).
  void PathTracer::Gpu::completeRegir() {
    auto &r = regir;
    if (!r.pending)
      return;
    r.pending = false;
    void *mapped = nullptr;
    check(vkMapMemory(device, r.readback->memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    const VkMappedMemoryRange range{
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = r.readback->memory, .size = VK_WHOLE_SIZE};
    const auto result = vkInvalidateMappedMemoryRanges(device, 1, &range);
    uint32_t counters[3] = {};
    if (result == VK_SUCCESS)
      std::memcpy(counters, mapped, sizeof(counters));
    vkUnmapMemory(device, r.readback->memory);
    check(result);
    trace::g_lightCellState = {trace::g_lightCellState.active, counters[0], counters[1], counters[2], Regir::capacity};
  }

  // Before any pass samples lights: clear this frame's registration table and
  // fill the pools of the cells registered last frame.
  void PathTracer::Gpu::recordRegir(VkCommandBuffer command) {
    auto &r = regir;
    if (!r.active)
      return;
    gpu::GpuScope scope(command, "Light cell presampling (ReGIR)");
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    if (r.lamps) {
      // The last frame's counters, then from zero; a new table empty.
      const VkDeviceSize counters = VkDeviceSize(Regir::capacity) * 20;
      if (r.valid) {
        const VkBufferCopy copy{counters, 0, 16};
        vkCmdCopyBuffer(command, r.table->handle, r.readback->handle, 1, &copy);
        r.pending = true;
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
      }
      vkCmdFillBuffer(command, r.table->handle, r.valid ? counters : 0, VK_WHOLE_SIZE, 0);
    } else
      vkCmdFillBuffer(command, r.cells[r.writeIndex]->handle, 0, VK_WHOLE_SIZE, 0);
    if (r.valid) {
      barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      bindTrace(command, r.presample, layout, defaultFeatures);
      vkCmdDispatch(command, r.lamps ? Regir::capacity : Regir::capacity * Regir::slots / 64, 1, 1);
    }
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    r.valid = true; // this frame registers the next frame's cells
  }
} // namespace remix
