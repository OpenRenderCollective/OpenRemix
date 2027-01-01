#pragma once
#include "platform/gpu_timings.h"
#include "platform/perf_stats.h"
#include "platform/perf_steps.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <variant>

// The performance log (docs/features/performance-log.md): one file, written by
// a thread of its own. The threads that render hand over small events and
// never wait for it: no locks, no text and no file on their side. Everything
// else is in perf_collector.h.
namespace remix::perf {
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
  // A line of text for the log, or (standing) what is now asked for and not in
  // effect, which the frame lines repeat until it changes.
  struct Note {
    std::string text;
    bool standing = false, warning = false;
  };
  // The times of a frame's passes, at the detailed level.
  struct Passes {
    std::unique_ptr<gpu::FrameTimings> timings;
  };
  // At the detailed level, which frames carry the pass timers: half of them,
  // in no rhythm that the game's own could meet, so that the timers' cost shows
  // as the difference between the two halves.
  inline bool passesTimed(uint64_t frame) { return (frame * 0x9e3779b97f4a7c15ull) >> 63; }
  using Event = std::variant<std::monostate, Picture, Frame, Step, Note, Passes>;

  class Log {
  public:
    // False when the file cannot be written: the log then stays off.
    bool start(const std::filesystem::path &file);
    // Writes the summary and ends the thread.
    void stop();
    bool running() const { return m_running.load(std::memory_order_relaxed); }
    // The detailed level: the lines for measuring, not only those for players.
    void setDetailed(bool detailed) { m_detailed.store(detailed, std::memory_order_relaxed); }
    bool detailed() const { return running() && m_detailed.load(std::memory_order_relaxed); }

    // Any thread; never waits. Events that found no room are counted.
    void push(Event &&event);
    // Returns when everything handed over so far is in the file, at the latest
    // after a second. For the moment before the program may end.
    void flush();

  private:
    struct Writer;
    Writer *m_writer = nullptr; // made by the first start, never destroyed
    std::atomic<bool> m_running{false}, m_detailed{false};
    std::atomic<uint64_t> m_lost{0};
  };
  Log &log();
  const char *version(); // of OpenRemix
} // namespace remix::perf
