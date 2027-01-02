#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// The arithmetic of the performance figures (timings.txt and the performance
// log), without Vulkan: percentiles that leave nothing out, and the card's
// working and idle time from its own clock.
namespace remix::perf {
  struct ZoneTimes; // perf_zones.h

  // A slow frame, for every line of the log: one that took clearly longer than
  // the usual one before it. One missed refresh is over this at 30 frames a
  // second as at 240.
  inline constexpr double slowTimes = 1.4, slowMilliseconds = 1;
  inline bool isSlow(double milliseconds, double usual) {
    return milliseconds > slowTimes * usual && milliseconds > usual + slowMilliseconds;
  }

  // Every value counts: slow ones are neither dropped nor averaged away.
  struct Distribution {
    size_t count = 0; // 0: nothing was measured, the rest means nothing
    double p50 = 0, p95 = 0, p99 = 0, maximum = 0, average = 0;
    double slowest1 = 0, slowest5 = 0; // means of the slowest 1 % and 5 %, at least one value
  };
  inline Distribution distribution(std::vector<float> values) {
    Distribution out;
    out.count = values.size();
    if (values.empty())
      return out;
    std::sort(values.begin(), values.end());
    const auto at = [&](double q) {
      return double(values[std::min(values.size() - 1, size_t(q * double(values.size())))]);
    };
    out.p50 = at(.5), out.p95 = at(.95), out.p99 = at(.99);
    out.maximum = values.back();
    const size_t of1 = std::max<size_t>(1, values.size() / 100), of5 = std::max<size_t>(1, values.size() / 20);
    double sum = 0;
    for (size_t i = 0; i < values.size(); ++i) { // the slowest first
      sum += values[values.size() - 1 - i];
      if (i + 1 == of1)
        out.slowest1 = sum / double(of1);
      if (i + 1 == of5)
        out.slowest5 = sum / double(of5);
    }
    out.average = sum / double(values.size());
    return out;
  }

  // One frame on the card, from the timestamps at the two ends of its command
  // buffer. busy: the wall time from its first command to its last that no
  // earlier frame's commands took. It says that the card had work, not how
  // well that work filled it, and a wait inside the frame (for the screen's
  // image) is part of it. idle: nothing of ours to do before the frame began.
  struct CardFrame {
    bool measured = false, idleMeasured = false; // idle needs the frame before
    bool passesTimed = false;                    // it also carried the pass timers
    double busy = 0, idle = 0;                   // milliseconds
    uint64_t frame = 0;
  };
  class CardClock {
  public:
    // Frames in the order of the queue; raw ticks, of which validBits count.
    CardFrame add(uint64_t start, uint64_t end, uint32_t validBits, double nanosecondsPerTick) {
      CardFrame out;
      if (!validBits)
        return out;
      const auto milliseconds = [&](uint64_t from, uint64_t to) {
        // Sign extended from the counter's width: a frame may begin before the last one ended.
        const uint32_t unused = validBits >= 64 ? 0 : 64 - validBits;
        return double(int64_t((to - from) << unused) >> unused) * nanosecondsPerTick / 1e6;
      };
      out.measured = true;
      out.busy = std::max(0.0, milliseconds(start, end));
      if (m_any) {
        const double gap = milliseconds(m_end, start);
        out.idleMeasured = true;
        out.idle = std::max(0.0, gap);
        if (gap < 0)
          out.busy = std::max(0.0, milliseconds(m_end, end));
      }
      m_any = true;
      m_end = end;
      return out;
    }
    void reset() { m_any = false; }

  private:
    bool m_any = false;
    uint64_t m_end = 0;
  };

  // A frame as the thread that renders it saw it, milliseconds of wall time.
  // The parts up to queueLock follow each other within render; those of
  // record are nested in it (raster preparation, the tracer's surfaces with
  // their materials, acceleration structures, tables and passes, and within
  // those its geometry, uploads and allocations).
  struct RenderedFrame {
    double render = 0, present = 0, record = 0, fence = 0, acquire = 0, submit = 0, queuePresent = 0, release = 0;
    double scene = 0, setup = 0, queueLock = 0;
    double raster = 0, surfaces = 0, material = 0, traceAccel = 0, table = 0, passes = 0, composite = 0;
    double geometry = 0, upload = 0, allocation = 0;
    uint64_t bufferAllocations = 0, memoryAllocations = 0;
    CardFrame card; // the newest frame the card had finished by then, one or two frames older
    uint64_t frame = 0;
    int64_t began = 0, ended = 0; // steady clock, nanoseconds; 0: not rendered
    uint32_t thread = 0;          // threadNumber (perf_steps.h)
    double processor = -1;        // processor time between them, milliseconds; below 0: not known exactly
    // What was done in it by name; without a thread of its own, the host's has it.
    std::shared_ptr<const ZoneTimes> zones{};
  };

  // One Present call of the host, milliseconds of wall time. The parts up to
  // after follow each other within total; interval is from this call to the
  // next one, so the call and the host's own work after it.
  struct HostFrame {
    double total = 0, requests = 0, mutex = 0, present = 0, sleep = 0, mods = 0, after = 0, interval = 0;
    bool renderThread = false; // the frame is rendered on a thread of its own
    double wait = 0;           // of present: waiting for that thread's previous frame
    RenderedFrame waited;      // that frame; without the thread, the one this call rendered
    // Of the host's part of the interval: inside OpenRemix's resource calls
    // (CreateTexture, CreateMesh, DrawInstance, ...), and the longest of them.
    double api = 0, apiLongest = 0;
    const char *apiLongestName = "";
    int64_t entered = 0; // steady clock, nanoseconds
    uint32_t thread = 0;
    double processor = -1;                    // processor time over the interval, milliseconds; below 0: not known
    std::shared_ptr<const ZoneTimes> zones{}; // of the interval
  };

  // What was drawn for a frame time: figures of two runs compare only when
  // this is the same.
  struct Work {
    const char *renderer = "none"; // "ray traced", "raster" or "Forward+"
    const char *upscaler = "no upscaler";
    char mode[24] = ""; // the upscaler's quality setting
    uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    double lit = -1;       // share of the pixels the lighting pass is run for; below 0: does not apply
    double cacheHits = -1; // share of the light cache's queries it answered; below 0: no light cache
    uint32_t cacheEntries = 0;
    uint32_t bounces = 0, lights = 0, activeLights = 0;
    uint64_t instances = 0;
    const char *unit = "instances"; // of instances: "draws" without ray tracing
    bool vsync = false, lowLatency = false;
    uint32_t generated = 0; // pictures that frame generation puts after each rendered one
    bool operator==(const Work &) const = default;
  };
  // The card's memory as the driver counts it for this process.
  struct CardMemory {
    uint64_t used = 0, allowed = 0; // bytes; allowed 0: not known
  };
} // namespace remix::perf
