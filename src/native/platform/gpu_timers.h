#pragma once
#include "platform/gpu_frames.h"
#include "platform/gpu_markers.h"
#include "platform/gpu_timings.h"
#include "platform/perf_zones.h"
#include <cstdio>
#include <string>
#include <vulkan/vulkan.h>

// GPU pass timers ("rtx.native.gpuPassTimers", default off): timestamp ranges
// around every pass of a frame's command buffer. The runtime owns one
// GpuTimers; while it records a frame with the setting on, that recorder is
// the recording thread's current one and GpuScope (any backend) adds a range
// to it. With the setting off nothing is current, and a scope records nothing.
//
// Every timestamp is written at VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT: it is
// latched once all previously recorded work on the queue has completed, so a
// range measures elapsed completion time between its boundaries. These writes
// do not block subsequent commands: pipeline stages from neighbouring passes
// can overlap, so a child range is not an isolated cost for its draw calls.
// Compare whole-frame time and workload counters when another pass changes.
// Results are read after the frame slot's fence
// (beginFrame), without waiting: a slot whose queries are not all available
// is skipped. Each range is also a debug label (VK_EXT_debug_utils, when the
// instance has it) so captures in Nsight or RenderDoc carry the pass names.
//
// Parts ("rtx.native.gpuPassTimerParts", default off, with the timers): what
// lies between the passes (barriers, fills, copies, argument dispatches) gets
// ranges of its own, named by kind and by the area recorded (gpu::area). A
// part inside a pass is the pass's and gets none. The two stamps around a
// barrier hold the wait it puts on the queue; work that a later launch only
// starts more slowly for it still counts to that launch.
namespace remix::gpu {
  class GpuTimers;
  // The recorder of the frame the calling thread is recording, or null.
  inline thread_local GpuTimers *currentTimers = nullptr;
  // What the thread is recording, for the names of parts. A literal, or null.
  inline thread_local const char *currentArea = nullptr;
  inline void area(const char *name) { currentArea = name; }

  class GpuTimers {
  public:
    static constexpr uint32_t maxPasses = 127;
    // Parts have places of their own: they never displace a pass.
    static constexpr uint32_t maxParts = 160;
    static constexpr uint32_t passQueries = 2 * maxPasses + 2, queryCount = passQueries + 2 * maxParts;
    GpuTimers() = default;
    GpuTimers(const GpuTimers &) = delete;
    GpuTimers &operator=(const GpuTimers &) = delete;
    ~GpuTimers() { shutdown(); }

    // writeMarker: vkCmdWriteBufferMarkerAMD, null without the extension.
    void initialize(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily,
                    PFN_vkCmdWriteBufferMarkerAMD writeMarker = nullptr) {
      shutdown();
      m_device = device;
      m_queueFamily = queueFamily;
      VkPhysicalDeviceProperties properties{};
      vkGetPhysicalDeviceProperties(physical, &properties);
      uint32_t count = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
      std::vector<VkQueueFamilyProperties> families(count);
      vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
      m_validBits = queueFamily < count ? families[queueFamily].timestampValidBits : 0;
      m_period = properties.limits.timestampPeriod;
      // Null without VK_EXT_debug_utils on the instance.
      m_beginLabel = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
          vkGetDeviceProcAddr(device, "vkCmdBeginDebugUtilsLabelEXT"));
      m_endLabel =
          reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(vkGetDeviceProcAddr(device, "vkCmdEndDebugUtilsLabelEXT"));
      if (!m_beginLabel || !m_endLabel)
        m_beginLabel = nullptr, m_endLabel = nullptr;
      m_markers.initialize(physical, device, writeMarker);
    }
    // Before vkDestroyDevice, with the device idle.
    void shutdown() {
      if (currentTimers == this)
        currentTimers = nullptr;
      for (auto &slot : m_slots) {
        if (slot.pool)
          vkDestroyQueryPool(m_device, slot.pool, nullptr);
        slot = {};
      }
      m_markers.shutdown();
      m_latest = {};
      m_harvested = false;
      m_open.clear();
      m_recording = nullptr;
      m_device = VK_NULL_HANDLE;
    }
    bool supported() const { return m_device && m_validBits != 0; }
    bool markersSupported() const { return m_markers.supported(); }

    // Recording thread, after the slot's fence and vkBeginCommandBuffer:
    // takes the slot's previous frame (never waits), then starts this one and
    // becomes the thread's current recorder. timed: with timestamps. detailed
    // (the performance log wants passes): with markers where there are any, also in
    // frames that are not timed, and latest() stays the newest timed frame.
    // parts: a timed frame's parts between its passes too.
    void beginFrame(VkCommandBuffer command, uint32_t slot, bool timed, uint64_t frame, VkExtent2D render,
                    VkExtent2D output, bool detailed = false, bool parts = false) {
      if (slot >= gpuFrameCount)
        return;
      auto &s = m_slots[slot];
      harvest(s);
      timed = timed && supported();
      s.marked = detailed && m_markers.prepare();
      if (!timed && !detailed)
        m_latest = {};
      if (!timed && !s.marked) {
        m_recording = nullptr;
        if (currentTimers == this)
          currentTimers = nullptr;
        return;
      }
      if (timed && !s.pool) {
        const VkQueryPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                         .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                         .queryCount = queryCount};
        if (vkCreateQueryPool(m_device, &info, nullptr, &s.pool) != VK_SUCCESS) {
          s.pool = VK_NULL_HANDLE;
          return;
        }
      }
      s.timed = timed;
      if (timed)
        vkCmdResetQueryPool(command, s.pool, 0, parts ? queryCount : passQueries);
      if (s.marked)
        m_markers.beginFrame(slot);
      s.ranges.clear();
      s.queries = 1;
      s.truncated = 0;
      s.partCount = 0;
      s.parts = timed && parts;
      s.frame = frame;
      s.render = render;
      s.output = output;
      m_open.clear();
      m_recording = &s;
      m_command = command;
      stamp(0);
      currentTimers = this;
    }
    // Before vkEndCommandBuffer: closes open ranges and the frame.
    void endFrame(VkCommandBuffer command) {
      if (currentTimers == this)
        currentTimers = nullptr;
      if (!m_recording || command != m_command)
        return;
      while (!m_open.empty())
        end(command, m_open.back());
      auto &s = *m_recording;
      s.end = s.queries++;
      stamp(s.end);
      s.pending = s.timed;
      m_recording = nullptr;
    }
    // Recording failed before endFrame: the frame keeps no results.
    void abandon() {
      if (currentTimers == this)
        currentTimers = nullptr;
      if (m_recording)
        m_recording->pending = false;
      m_recording = nullptr;
      m_open.clear();
    }

    // A range in the frame's command buffer; noPass when not recorded.
    uint32_t begin(VkCommandBuffer command, const char *name, uint32_t width, uint32_t height, bool part = false) {
      if (!m_recording || command != m_command)
        return noPass;
      auto &s = *m_recording;
      if (part ? s.partCount >= maxParts : s.ranges.size() - s.partCount >= maxPasses) {
        ++s.truncated;
        return noPass;
      }
      s.partCount += part;
      PassRange range;
      for (size_t i = 0; name && name[i] && i + 1 < sizeof(range.name); ++i)
        range.name[i] = name[i];
      range.width = width;
      range.height = height;
      range.parent = m_open.empty() ? noPass : m_open.back();
      range.depth = uint32_t(m_open.size());
      range.begin = range.end = s.queries++;
      stamp(range.begin);
      if (s.marked)
        m_markers.started(command, slotOf(s), uint32_t(s.ranges.size()) + 1);
      if (m_beginLabel) {
        const VkDebugUtilsLabelEXT label{.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT, .pLabelName = range.name};
        m_beginLabel(command, &label);
      }
      const auto id = uint32_t(s.ranges.size());
      s.ranges.push_back(range);
      m_open.push_back(id);
      return id;
    }
    // A part between passes: its kind and the area, "Barrier (wavefront)".
    uint32_t beginPart(VkCommandBuffer command, const char *kind) {
      // Between passes: in the frame, or in the one range around the tracer's passes.
      if (!m_recording || !m_recording->parts || m_open.size() > 1)
        return noPass;
      char name[sizeof(PassRange::name)];
      if (currentArea)
        std::snprintf(name, sizeof(name), "%s (%s)", kind, currentArea);
      else
        std::snprintf(name, sizeof(name), "%s", kind);
      return begin(command, name, 0, 0, true);
    }
    void end(VkCommandBuffer command, uint32_t id) {
      if (!m_recording || command != m_command || id == noPass || id >= m_recording->ranges.size() ||
          m_recording->ranges[id].end != m_recording->ranges[id].begin)
        return;
      // Ranges close innermost first; closing an outer one closes those inside.
      while (!m_open.empty()) {
        const auto open = m_open.back();
        m_open.pop_back();
        auto &range = m_recording->ranges[open];
        range.end = m_recording->queries++;
        stamp(range.end);
        if (m_recording->marked)
          // Every pass begun so far has finished, but for the ones around it.
          m_markers.finished(command, slotOf(*m_recording), uint32_t(m_recording->ranges.size()));
        if (m_endLabel)
          m_endLabel(command);
        if (open == id)
          break;
      }
    }
    // How far the GPU came in a slot's submitted frame whose fence does not
    // signal: "not begun" (what it waits for never came), or the passes begun
    // and not finished, outermost first. Empty when the frame is neither
    // marked nor timed.
    std::string stalled(uint32_t slot) const {
      if (slot >= gpuFrameCount)
        return {};
      const auto &s = m_slots[slot];
      if (s.marked) {
        std::vector<std::string> names;
        for (const auto &range : s.ranges)
          names.push_back(range.name);
        return m_markers.position(slot, names);
      }
      if (!s.pool || !s.pending)
        return {};
      std::vector<uint64_t> values(size_t(s.queries) * 2);
      if (vkGetQueryPoolResults(m_device, s.pool, 0, s.queries, values.size() * sizeof(uint64_t), values.data(),
                                2 * sizeof(uint64_t),
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) < 0)
        return {};
      // The slot's queries are reset by the frame itself: until it begins they
      // hold the frame before.
      if (values[1] && values[0] == s.previousStart)
        return "not begun";
      std::string text;
      uint32_t finished = 0;
      const char *last = "none";
      for (const auto &range : s.ranges) {
        const bool begun = values[2 * range.begin + 1] != 0, ended = values[2 * range.end + 1] != 0;
        if (ended)
          ++finished, last = range.name;
        else if (begun)
          text += std::string(text.empty() ? "in " : " > ") + range.name;
      }
      return (text.empty() ? "between passes" : text) + " (" + std::to_string(finished) + " of " +
             std::to_string(s.ranges.size()) + " passes finished, last: " + last + ")";
    }
    // The newest completed frame (two frames old with two frame slots).
    const FrameTimings &latest() const { return m_latest; }
    // latest(), when the last beginFrame has just read it; else null.
    const FrameTimings *finished() const { return m_harvested ? &m_latest : nullptr; }

  private:
    struct Slot {
      VkQueryPool pool = VK_NULL_HANDLE;
      std::vector<PassRange> ranges;
      uint32_t queries = 0, end = 0, truncated = 0, partCount = 0;
      uint64_t previousStart = 0; // the last read frame's first timestamp
      uint64_t frame = 0;
      VkExtent2D render{}, output{};
      bool pending = false;                              // timed and submitted
      bool timed = false, marked = false, parts = false; // what this frame records
    };
    uint32_t slotOf(const Slot &s) const { return uint32_t(&s - m_slots); }
    void stamp(uint32_t query) {
      if (m_recording->timed)
        vkCmdWriteTimestamp(m_command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_recording->pool, query);
    }
    void harvest(Slot &s) {
      m_harvested = false;
      if (!s.pending || !s.pool)
        return;
      s.pending = false;
      // Value and availability per query; no WAIT: the fence has signaled.
      std::vector<uint64_t> values(size_t(s.queries) * 2);
      const auto result =
          vkGetQueryPoolResults(m_device, s.pool, 0, s.queries, values.size() * sizeof(uint64_t), values.data(),
                                2 * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
      if (result != VK_SUCCESS)
        return;
      s.previousStart = values[0];
      std::vector<uint64_t> stamps(s.queries);
      for (uint32_t i = 0; i < s.queries; ++i) {
        if (!values[2 * i + 1])
          return;
        stamps[i] = values[2 * i];
      }
      m_latest = resolve(s.ranges, stamps.data(), 0, s.end, m_validBits, m_period);
      m_latest.truncated = s.truncated;
      m_latest.queueFamily = m_queueFamily;
      m_latest.frame = s.frame;
      m_latest.renderWidth = s.render.width;
      m_latest.renderHeight = s.render.height;
      m_latest.outputWidth = s.output.width;
      m_latest.outputHeight = s.output.height;
      m_harvested = true;
    }
    VkDevice m_device = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0, m_validBits = 0;
    double m_period = 0;
    PFN_vkCmdBeginDebugUtilsLabelEXT m_beginLabel = nullptr;
    PFN_vkCmdEndDebugUtilsLabelEXT m_endLabel = nullptr;
    Slot m_slots[gpuFrameCount];
    Slot *m_recording = nullptr;
    VkCommandBuffer m_command = VK_NULL_HANDLE;
    std::vector<uint32_t> m_open;
    FrameTimings m_latest;
    bool m_harvested = false;
    GpuMarkers m_markers;
  };

  // A timed pass in the current frame, from construction to destruction (or
  // close()). Name and resolution are copied. No-op without a current recorder
  // or in another command buffer (e.g. a secondary).
  // Always also a part of the recording thread's frame (perf::Zone), by the
  // same name or `zone`, which must be a literal: with a name that is not one,
  // give it.
  class GpuScope {
  public:
    GpuScope(VkCommandBuffer command, const char *name, uint32_t width = 0, uint32_t height = 0,
             const char *zone = nullptr)
        : m_zone(zone ? zone : name), m_command(command) {
      if (auto *timers = currentTimers) {
        m_timers = timers;
        m_id = timers->begin(command, name, width, height);
      }
    }
    GpuScope(VkCommandBuffer command, const char *name, VkExtent2D extent, const char *zone = nullptr)
        : GpuScope(command, name, extent.width, extent.height, zone) {}
    GpuScope(const GpuScope &) = delete;
    GpuScope &operator=(const GpuScope &) = delete;
    ~GpuScope() { close(); }
    void close() {
      // The recorder may have finished the frame (endFrame closes open ranges).
      if (m_timers && m_timers == currentTimers)
        m_timers->end(m_command, m_id);
      m_timers = nullptr;
      m_zone.close();
    }

  private:
    perf::Zone m_zone;
    VkCommandBuffer m_command;
    GpuTimers *m_timers = nullptr;
    uint32_t m_id = noPass;
  };
  // A part between the passes (barrier, fill, copy, argument dispatch), from
  // construction to destruction. Without the parts setting: one test.
  class GpuPart {
  public:
    GpuPart(VkCommandBuffer command, const char *kind) : m_command(command) {
      if (auto *timers = currentTimers)
        if ((m_id = timers->beginPart(command, kind)) != noPass)
          m_timers = timers;
    }
    GpuPart(const GpuPart &) = delete;
    GpuPart &operator=(const GpuPart &) = delete;
    ~GpuPart() {
      if (m_timers && m_timers == currentTimers)
        m_timers->end(m_command, m_id);
    }

  private:
    VkCommandBuffer m_command;
    GpuTimers *m_timers = nullptr;
    uint32_t m_id = noPass;
  };
  inline bool timing() { return currentTimers != nullptr; }
} // namespace remix::gpu
