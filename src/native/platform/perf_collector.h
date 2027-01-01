#pragma once
#include "platform/perf_calls.h"
#include "platform/perf_log.h"
#include "platform/perf_spikes.h"
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Turns the events of the performance log into its lines. No clock, thread or
// file of its own, so it can be tested with made-up frames.
//
// What the figures mean, for every line:
// - Frame time is the wall time between two rendered pictures leaving the
//   present call. Generated, copied and repeated pictures are counted apart.
// - Nothing is left out of a percentile, a maximum or a sum.
// - What was not measured is "n/a".
namespace remix::perf {
  // The wall time of rendered pictures over a whole run, in bins of 1 %.
  class Histogram {
  public:
    void add(double milliseconds);
    Distribution distribution() const; // percentiles within 1 %

  private:
    std::array<uint32_t, 1600> m_bins{}; // from 0.01 ms up
    uint64_t m_count = 0;
    double m_sum = 0, m_maximum = 0;
  };

  // Mean and range of something that moves from frame to frame.
  struct Range {
    double sum = 0, lowest = 0, highest = 0;
    uint64_t count = 0;
    void add(double value) {
      lowest = count ? std::min(lowest, value) : value;
      highest = count ? std::max(highest, value) : value;
      sum += value;
      ++count;
    }
    double mean() const { return count ? sum / double(count) : 0; }
  };

  // callTotals at one moment.
  struct CallSums {
    std::array<std::array<uint64_t, 2>, callCount> calls{}; // calls, nanoseconds
    static CallSums current();
  };

  // stepTotals at one moment.
  struct StepSums {
    struct Sum {
      uint64_t count = 0, nanoseconds = 0, bytes = 0;
    };
    std::array<Sum, causeCount> causes{};
    static StepSums current();
  };

  // The card's passes over a stretch of frames: the self time of each by a
  // short name, and the time between them by the names on both sides. A frame
  // without a pass counts as 0 for it, so the averages add up to the frame's.
  class PassTimes {
  public:
    void add(const gpu::FrameTimings &frame);
    // "Name=p50/p95/max ..." by average, as Remix Plus writes them.
    std::string passes() const { return rows(m_passes, SIZE_MAX); }
    std::string gaps(size_t most) const { return rows(m_gaps, most); }
    // "Name=p50/p95" of the largest and of all others together.
    std::string largest(size_t most) const;
    std::vector<float> frames, sums; // the whole frame, and its passes together; ms
    uint32_t truncated = 0;          // passes not timed for want of queries

  private:
    using Table = std::map<std::string, std::vector<float>>;
    std::vector<std::pair<const std::string *, Distribution>> sorted(const Table &table) const;
    std::string rows(const Table &table, size_t most) const;
    static void put(Table &table, const std::map<std::string, double> &frame, size_t samples);
    Table m_passes, m_gaps;
  };

  // What the frames of a stretch of time had in common.
  struct Window {
    int64_t began = 0;
    uint64_t firstFrame = 0, lastFrame = 0;
    std::vector<float> intervals{}; // between rendered pictures
    std::array<uint64_t, Picture::KindCount> pictures{};
    uint64_t calls = 0; // of Present
    HostFrame host{};   // sums
    std::vector<float> busy{}, idle{};
    std::vector<float> timed{}, untimed{}; // busy, by whether the frame carried the pass timers
    PassTimes passes{};
    Range lit{}, cacheHits{}, instances{}, activeLights{};
    uint32_t workChanges = 0;
    StepSums steps{}; // when it began
    CallSums calledBefore{};
    FrameParts parts{};          // sums, of both threads whole
    std::vector<LaidOut> laid{}; // every rendered picture
    ProcessorSample sample{};    // when it began
    bool sampled = false;
  };

  // What the frame time waits for, and by how much.
  struct Limit {
    std::string name;     // "GPU-bound", "CPU-bound (the game)", ...
    double busy = -1;     // share of the wall time the card had work; below 0: not measured
    double idle = 0;      // ms a frame
    double frame = 0;     // ms a frame, between calls of Present
    double processor = 0; // ms a frame the busier of the two processor threads worked
  };
  Limit limitOf(const Window &window);

  class Collector {
  public:
    void take(Event &&event);
    void addSample(const ProcessorSample &sample);
    // Lines that are due at this time; lost: events that found no room so far.
    std::vector<Line> advance(int64_t now, bool detailed, uint64_t lost);
    // The running window, for a program that ends without a word.
    std::string soFar(int64_t now) const;
    std::string summary(int64_t now) const;

    static constexpr int64_t perfInterval = 30'000'000'000;
    static constexpr size_t detailedFrames = 300;
    static constexpr int64_t memoryInterval = 5'000'000'000;
    static constexpr uint64_t memoryGrowth = 128ull << 20;

  private:
    void addPicture(const Picture &picture);
    void addFrame(const Frame &frame);
    std::string perfText(const Window &window, int64_t now) const;
    std::string frameText(const Window &window, int64_t now) const;
    void restartDetail(int64_t now);
    void addPassLines(const Window &window);
    std::string sceneText(const Window &window) const;
    std::string callsText(const Window &window) const;
    void checkMemory(int64_t now);
    void addCauseLines(Window &window);
    std::string ranText(const Window &window) const;
    std::string workText(const Window &window) const;

    Window m_window, m_detail;
    int64_t m_began = 0, m_lastRendered = 0;
    bool m_silent = false;      // said that no pictures come
    bool m_saidUntimed = false; // that no frame carries pass timers
    ProcessorSample m_sample;
    bool m_sampled = false;
    Work m_work;
    CardMemory m_memory, m_memoryPeak;
    uint64_t m_memoryBase = 0; // the least in use since the last [VramGrowth]
    int64_t m_memoryBaseAt = 0;
    StepSums m_memorySteps;
    std::string m_inactive;
    std::vector<Line> m_lines;
    Histogram m_all;
    Spikes m_spikes;
    uint64_t m_detailSpikes = 0, m_detailLogged = 0; // when m_detail began
    uint64_t m_rendered = 0, m_lost = 0;
  };
} // namespace remix::perf
