#pragma once
#include "platform/perf_switch.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

// Work that can hold up a frame from anywhere, on any thread: one Timed object
// at each place. Two clock reads each while the performance log is on, else
// nothing. What took a tenth of a millisecond or more is handed to the log, which
// holds it against the slow frames ([Slow]). Header-only, so that a library with such a
// place needs nothing else of the log.
namespace remix::perf {
  enum class Cause : uint8_t { Compile, Allocate, Free, ModLoad, Present, Swapchain, Host, Count };
  inline constexpr size_t causeCount = size_t(Cause::Count);

  inline int64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  // A small number for the calling thread, the same for its whole life.
  inline uint32_t threadNumber() {
    static std::atomic<uint32_t> next{0};
    thread_local const uint32_t number = ++next;
    return number;
  }

  struct Step {
    Cause cause = Cause::Compile;
    uint32_t thread = 0;
    int64_t began = 0, ended = 0;
    uint64_t bytes = 0;
    char detail[48] = ""; // what it worked on; never a path
  };
  // All of them while the log was on, the short ones too.
  struct StepTotal {
    std::atomic<uint64_t> count{0}, nanoseconds{0}, bytes{0};
  };
  inline StepTotal stepTotals[causeCount];
  inline std::atomic<void (*)(const Step &)> stepSink{nullptr}; // set by the log

  class Timed {
  public:
    explicit Timed(Cause cause, uint64_t bytes = 0, std::string_view detail = {}) {
      if (!on())
        return;
      m_step.cause = cause;
      m_step.bytes = bytes;
      std::copy_n(detail.data(), std::min(detail.size(), std::size(m_step.detail) - 1), m_step.detail);
      m_step.began = now();
    }
    Timed(const Timed &) = delete;
    Timed &operator=(const Timed &) = delete;
    ~Timed() {
      if (!m_step.began)
        return;
      m_step.ended = now();
      add(m_step);
    }
    // One that was timed elsewhere, on the calling thread.
    static void add(Step &step) {
      const auto took = step.ended - step.began;
      auto &total = stepTotals[size_t(step.cause)];
      total.count.fetch_add(1, std::memory_order_relaxed);
      total.nanoseconds.fetch_add(uint64_t(took), std::memory_order_relaxed);
      total.bytes.fetch_add(step.bytes, std::memory_order_relaxed);
      if (took < 100'000)
        return;
      if (const auto sink = stepSink.load(std::memory_order_acquire)) {
        step.thread = threadNumber();
        sink(step);
      }
    }

  private:
    Step m_step;
  };
  // One call, timed: timed(Cause::Allocate, size, [&] { return vkAllocateMemory(...); })
  template <class Call> auto timed(Cause cause, uint64_t bytes, Call &&call) {
    Timed step(cause, bytes);
    return call();
  }
} // namespace remix::perf
