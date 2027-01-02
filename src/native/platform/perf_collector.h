#pragma once
#include "platform/perf_calls.h"
#include "platform/perf_limit.h"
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
// What the figures mean, for every row:
// - Frame time is the wall time between two rendered pictures leaving the
//   present call. Generated, copied and repeated pictures are counted apart.
// - Nothing is left out of a percentile, a maximum or a sum.
// - First the whole, then its parts, which add up to it with the rest.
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

  // The card's passes over a stretch of frames: the self time of each by name,
  // and the time between them by the names on both sides. A frame without a pass
  // counts as 0 for it, so the averages add up to the frame's.
  class PassTimes {
  public:
    void add(const gpu::FrameTimings &frame);
    // [Pass] for each, [Gap] for those from least ms on, the others as one; the
    // largest mean first.
    void rows(std::vector<std::string> &lines, double least) const;
    std::vector<float> frames, sums; // the whole frame, and its passes together; ms
    uint32_t truncated = 0;          // passes not timed for want of queries

  private:
    using Table = std::map<std::pair<std::string, std::string>, std::vector<float>>;
    void put(Table &table, const std::map<std::pair<std::string, std::string>, double> &frame);
    std::vector<std::pair<Table::const_iterator, Distribution>> sorted(const Table &table) const;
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
    StepSums steps{}; // when it began
    CallSums calledBefore{};
    FrameParts parts{};          // sums, of both threads whole
    std::vector<LaidOut> laid{}; // every rendered picture
    ProcessorSample sample{};    // when it began
    bool sampled = false;
  };

  // Means a frame of what its two threads went through, milliseconds. Work is
  // the time in no wait that we know of, and it, the waits and idle add up to
  // the frame.
  struct ThreadTimes {
    double work = 0, waits = 0, idle = 0;
    double ran = notKnown; // processor time
  };
  struct Times {
    double frame = 0;
    bool renderThread = false;
    ThreadTimes host, render; // render: only with a thread of its own
    double othersRan = notKnown, faults = notKnown;
    double busy = notKnown, idle = notKnown; // the card's
    LimitFacts facts;
    double processor() const { return std::max(host.work, render.work); }
  };
  // now: the newest reading of the processor time; null: without.
  Times timesOf(const Window &window, const ProcessorSample *now);

  class Collector {
  public:
    void take(Event &&event);
    void addSample(const ProcessorSample &sample);
    // Rows that are due at this time; lost: events that found no room so far. The
    // first call, before any event, is where the log begins.
    std::vector<std::string> advance(int64_t now, Level level, uint64_t lost);
    // The first rows of a file: what was said once and still holds.
    std::vector<std::string> head(const char *date, Level level, uint32_t part) const;
    // The running report, for a program that ends without a word.
    std::string soFar(int64_t now) const;
    // The running report, then the whole run.
    std::vector<std::string> finish(int64_t now, Level level);

    static constexpr int64_t reportInterval = 30'000'000'000, reportIntervalPasses = 5'000'000'000;
    static constexpr uint64_t slowRows = 5; // slow frames of a report with rows, below Level::Detail
    static constexpr int64_t memoryInterval = 5'000'000'000;
    static constexpr uint64_t memoryGrowth = 128ull << 20;

  private:
    void addPicture(const Picture &picture);
    void addFrame(const Frame &frame);
    void addSettings(const Settings &settings);
    void checkMemory(int64_t now);
    void report(int64_t now, Level level);
    void restart(int64_t now);
    void threadRows(const Times &times, double least);
    void passRows(const Times &times);
    void sceneRow(const Window &window);
    void callRows(const Window &window);
    void besideRows(const Window &window);
    Row pictureRow() const;
    void framesIn(Row &row, const Distribution &frames, double seconds, const uint64_t *pictures,
                  const Spikes::Counts &counts) const;

    Window m_window;
    int64_t m_began = 0, m_lastRendered = 0;
    uint64_t m_reports = 0;
    bool m_silent = false; // said that no pictures come
    bool m_ending = false; // a change or a mark ends the report
    std::string m_section, m_nextSection;
    ProcessorSample m_sample;
    bool m_sampled = false;
    Work m_work;
    CardMemory m_memory, m_memoryPeak;
    int64_t m_processPeak = -1;
    uint64_t m_memoryBase = 0; // the least in use since the last [MemoryGrowth]
    int64_t m_memoryBaseAt = 0;
    StepSums m_memorySteps;
    std::vector<std::string> m_head;
    std::string m_inactive;
    std::map<std::string, std::string> m_settings;
    bool m_settingsKnown = false;
    std::vector<std::string> m_waiting; // after the report that they end
    std::vector<std::string> m_lines;
    Histogram m_all;
    Spikes m_spikes;
    std::array<uint64_t, Picture::KindCount> m_pictures{};
    uint64_t m_lost = 0, m_lostSaid = 0;
  };
} // namespace remix::perf
