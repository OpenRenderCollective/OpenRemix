#pragma once
#include <atomic>

// Whether the performance log records (docs/features/performance-log.md). While
// it does not, every part, step, count and lock that could be measured takes
// one look at this flag and does nothing else.
namespace remix::perf {
  inline std::atomic<bool> recording{false}; // set by the log alone
  inline bool on() { return recording.load(std::memory_order_relaxed); }
} // namespace remix::perf
