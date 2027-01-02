#pragma once
#include "platform/gpu_timings.h"
#include "platform/perf_stats.h"
#include "platform/perf_steps.h"
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <variant>

// The performance log (docs/features/performance-log.md): one file, written by
// a thread of its own, while rtx.native.performanceLog asks for it. The threads
// that render hand over small events and never wait for it: no locks, no text
// and no file on their side. Everything else is in perf_collector.h.
namespace remix::perf {
  // Each has all of the one before it.
  enum class Level : uint8_t {
    Off,
    Summary, // a report every 30 s, the longest slow frames in it, hangs
    Passes,  // a report every 5 s, the card's passes, the host's calls by name
    Detail,  // every slow frame
  };
  inline constexpr const char *levelNames[] = {"off", "summary", "passes", "detail"};

  // A picture handed to the screen: the moment the present call returned.
  struct Picture {
    enum Kind : uint8_t {
      Rendered,
      Generated, // by frame generation
      Copied,    // frame generation had nothing to go by: the rendered picture once more
      Repeated,  // nothing rendered, a renderer or its shaders are still being prepared
      KindCount
    } kind = Rendered;
    uint64_t frame = 0;
    int64_t at = 0;
  };
  struct Frame {
    HostFrame host;
    Work work;
    CardMemory memory;
  };
  struct Note {
    std::string text;
    enum Kind : uint8_t {
      Line,        // a whole row (perf_row.h)
      Head,        // one that is also repeated at the top of every further file
      NotInEffect, // what is asked for and not in effect now, until the next one
      Mark,        // the host's text
      Section      // the same, and a report begins with it
    } kind = Line;
  };
  // What is not at its default, each time it changed. Ends the running report.
  struct Settings {
    std::map<std::string, std::string> values;
  };
  // The times of a frame's passes, from Level::Passes on.
  struct Passes {
    std::unique_ptr<gpu::FrameTimings> timings;
  };
  // From Level::Passes on, which frames carry the pass timers: half of them,
  // in no rhythm that the host's own could meet, so that the timers' cost shows
  // as the difference between the two halves.
  inline bool passesTimed(uint64_t frame) { return (frame * 0x9e3779b97f4a7c15ull) >> 63; }
  using Event = std::variant<std::monostate, Picture, Frame, Step, Note, Settings, Passes>;

  class Log {
  public:
    // False when the file cannot be written: the log then stays off. The first
    // time in a program, the file there is kept as *.previous.log; later ones go on
    // in the same file.
    bool start(const std::filesystem::path &file, Level level = Level::Summary);
    // Writes the summary and ends the threads.
    void stop();
    bool running() const { return on(); }
    void setLevel(Level level) { m_level.store(level, std::memory_order_relaxed); }
    Level level() const { return on() ? m_level.load(std::memory_order_relaxed) : Level::Off; }
    bool passes() const { return level() >= Level::Passes; }

    // Any thread; never waits. Events that found no room are counted.
    void push(Event &&event);
    // Returns when everything handed over so far is in the file, at the latest
    // after a second. For the moment before the program may end.
    void flush();

    // Of a file. Then it is put aside as *.earlier.log, in the place of the one
    // before, and a new one begins.
    static constexpr uint64_t fileLimit = 16ull << 20;

  private:
    struct Writer;
    Writer *m_writer = nullptr; // made by the first start, never destroyed
    std::atomic<Level> m_level{Level::Off};
    std::atomic<uint64_t> m_lost{0};
  };
  Log &log();
  const char *version(); // of OpenRemix
} // namespace remix::perf
