#pragma once
#include <atomic>
#include <cstdint>

// The host's calls into OpenRemix, by name, since the start. Header-only, and
// without a lock: any thread of the host calls.
namespace remix::perf {
  // A slot belongs to the first name stored in it (a call site's
  // __builtin_FUNCTION, one pointer).
  struct CallTotal {
    std::atomic<const char *> name{nullptr};
    std::atomic<uint64_t> nanoseconds{0}, calls{0};
    std::atomic<uint64_t> longest{0}; // nanoseconds; since the log last took it
  };
  inline constexpr uint32_t callCount = 128;
  inline CallTotal callTotals[callCount];

  inline void addCall(const char *name, uint64_t nanoseconds) {
    for (auto &total : callTotals) {
      const char *owner = total.name.load(std::memory_order_relaxed);
      if (!owner && total.name.compare_exchange_strong(owner, name, std::memory_order_relaxed))
        owner = name;
      if (owner != name)
        continue;
      total.nanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
      total.calls.fetch_add(1, std::memory_order_relaxed);
      uint64_t longest = total.longest.load(std::memory_order_relaxed);
      while (nanoseconds > longest &&
             !total.longest.compare_exchange_weak(longest, nanoseconds, std::memory_order_relaxed))
        ;
      return;
    }
  }
} // namespace remix::perf
