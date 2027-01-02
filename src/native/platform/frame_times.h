#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

// When pictures were handed to the screen, for the performance overlay (ui/hud.h): the last frame
// times one by one, and how many pictures were rendered and generated. Written by whichever thread
// presents, one at a time, and read by the thread that builds the developer UI, without locks.
// While nobody wants them, a picture costs one look at a flag.
namespace remix {
  class FrameTimes {
  public:
    enum Kind : uint8_t { Rendered, Generated, KindCount };
    static constexpr size_t capacity = 1024;

    // By the reading thread. Starting anew forgets the pictures from before.
    void want(bool wanted) {
      if (wanted == this->wanted())
        return;
      if (wanted) {
        m_first.store(m_count.load(std::memory_order_acquire), std::memory_order_relaxed);
        m_last.store(0, std::memory_order_relaxed);
        for (auto &pictures : m_pictures)
          pictures.store(0, std::memory_order_relaxed);
      }
      m_wanted.store(wanted, std::memory_order_release);
    }
    bool wanted() const { return m_wanted.load(std::memory_order_acquire); }

    void picture(Kind kind, int64_t nanoseconds) {
      if (!wanted())
        return;
      m_pictures[kind].fetch_add(1, std::memory_order_relaxed);
      if (kind != Rendered)
        return;
      const int64_t before = m_last.exchange(nanoseconds, std::memory_order_relaxed);
      if (!before)
        return;
      const uint64_t index = m_count.load(std::memory_order_relaxed);
      m_intervals[index % capacity].store(float(double(nanoseconds - before) / 1e6), std::memory_order_relaxed);
      m_count.store(index + 1, std::memory_order_release);
    }
    // The newest times between two rendered pictures in milliseconds, oldest first; how many there were.
    size_t intervals(float *out, size_t most) const {
      const uint64_t end = m_count.load(std::memory_order_acquire), first = m_first.load(std::memory_order_relaxed);
      const size_t count = size_t(std::min<uint64_t>({end - first, most, capacity}));
      for (size_t i = 0; i < count; ++i)
        out[i] = m_intervals[(end - count + i) % capacity].load(std::memory_order_relaxed);
      return count;
    }
    uint64_t pictures(Kind kind) const { return m_pictures[kind].load(std::memory_order_relaxed); }

  private:
    std::atomic<bool> m_wanted{false};
    std::atomic<uint64_t> m_count{0}, m_first{0};
    std::atomic<int64_t> m_last{0};
    std::array<std::atomic<float>, capacity> m_intervals{};
    std::array<std::atomic<uint64_t>, KindCount> m_pictures{};
  };
} // namespace remix
