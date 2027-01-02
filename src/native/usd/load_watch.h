#pragma once
#include <array>
#include <chrono>
#include <cstdint>

namespace remix::usd {
  // How many loading mods a host is told of (remixapi_GetLoadingModCount). It
  // waits for them, so none may count for ever: not a load that does nothing (a
  // file that never opens), nor one that files written without end begin again
  // and again. What runs once frames end is the reader's to notice (unattended).
  class LoadWatch {
  public:
    using Clock = std::chrono::steady_clock;
    // Every part of `Mark` that a load moves forward.
    using Mark = std::array<uint64_t, 4>;
    static constexpr auto stalled = std::chrono::seconds(120), longest = std::chrono::seconds(900),
                          unattended = std::chrono::seconds(30);
    // Once a frame: the mods that load, and how far they are. What the host is told.
    uint32_t step(Clock::time_point now, uint32_t count, const Mark &mark) {
      if (!count) {
        loads_ = false;
        gaveUp_ = false;
        return 0;
      }
      if (!loads_)
        since_ = moved_ = now;
      else if (mark != mark_)
        moved_ = now;
      loads_ = true;
      mark_ = mark;
      gaveUp_ = gaveUp_ || now - moved_ > stalled || now - since_ > longest;
      return gaveUp_ ? 0 : count;
    }
    // This load is no longer waited for; until none runs any more.
    bool gaveUp() const { return gaveUp_; }

  private:
    bool loads_ = false, gaveUp_ = false;
    Mark mark_{};
    Clock::time_point since_{}, moved_{};
  };
} // namespace remix::usd
