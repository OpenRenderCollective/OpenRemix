#pragma once
#include "platform/watch.h"
#include <cstddef>
#include <cstdint>
#include <string_view>

// Says why no picture comes any more, from what the threads left in watch.h.
// One thread of the performance log looks once in a quarter of a second. It
// has all its memory beforehand and takes none of the locks it reports on, so
// that it still speaks when the heap itself is what hangs.
namespace remix::watch {
  // Text in memory of its own. What does not fit is cut off.
  class Text {
  public:
    Text &operator<<(std::string_view text);
    Text &operator<<(const char *text) { return *this << std::string_view(text ? text : "?"); }
    Text &operator<<(uint64_t value);
    Text &hexadecimal(uint32_t value);
    Text &seconds(double value); // "12.3 s"
    std::string_view view() const { return {m_text, m_size}; }
    void clear() { m_size = 0; }

  private:
    char m_text[16384];
    size_t m_size = 0;
  };

  class Watchdog {
  public:
    // Forgets the run before. now: ticks().
    void start(uint64_t now);
    void stop();
    // Adds what there is to say, whole lines; most times nothing.
    void look(uint64_t now, Text &out);

    static constexpr double limit = 10; // seconds

  private:
    enum class Life : uint8_t { Unknown, Exists, Ended };
    struct Known {
      uint32_t generation = 0;
      uint64_t handle = 0; // Windows: a thread's handle, 0 for none
      Life life = Life::Unknown;
      uint64_t endedAt = 0; // when it was found to be gone
      uint32_t exitCode = 0;
    };
    void lookAtThreads(uint64_t now);
    const char *trouble(uint64_t now) const; // null: nothing hangs
    void report(uint64_t now, const char *why, Text &out) const;
    void name(uint64_t thread, Text &out) const;
    const Known *known(uint64_t thread) const;
    static double since(uint64_t then, uint64_t now) { return now > then ? tickMilliseconds(now - then) / 1000 : 0; }

    Known m_known[threadCount];
    uint64_t m_started = 0;
    uint64_t m_hung = 0, m_hungAt = 0;                 // when it was reported (0: it is not), and since when it hangs
    uint64_t m_silent = 0, m_silentAt = 0;             // the same for a host that asks for nothing
    uint64_t m_begun = 0, m_completed = 0, m_jobs = 0; // when it was reported
  };
} // namespace remix::watch
