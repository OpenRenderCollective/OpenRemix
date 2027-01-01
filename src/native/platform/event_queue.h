#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace remix {
  // A bounded queue from any number of threads to one, without locks: push
  // never waits, and says so when the queue is full. Each cell's sequence
  // number tells whose turn it is (D. Vyukov's bounded queue).
  template <class T, size_t capacity> class EventQueue {
    static_assert((capacity & (capacity - 1)) == 0);

  public:
    EventQueue() : m_cells(new Cell[capacity]) {
      for (size_t i = 0; i < capacity; ++i)
        m_cells[i].sequence.store(i, std::memory_order_relaxed);
    }
    bool push(T &&value) {
      size_t at = m_tail.load(std::memory_order_relaxed);
      for (;;) {
        auto &cell = m_cells[at & (capacity - 1)];
        const auto turn = ptrdiff_t(cell.sequence.load(std::memory_order_acquire) - at);
        if (turn < 0)
          return false;
        if (turn > 0)
          at = m_tail.load(std::memory_order_relaxed);
        else if (m_tail.compare_exchange_weak(at, at + 1, std::memory_order_relaxed)) {
          cell.value = std::move(value);
          cell.sequence.store(at + 1, std::memory_order_release);
          return true;
        }
      }
    }
    // One thread only.
    bool pop(T &value) {
      auto &cell = m_cells[m_head & (capacity - 1)];
      if (cell.sequence.load(std::memory_order_acquire) != m_head + 1)
        return false;
      value = std::exchange(cell.value, T{});
      cell.sequence.store(m_head + capacity, std::memory_order_release);
      ++m_head;
      return true;
    }

  private:
    struct Cell {
      std::atomic<size_t> sequence;
      T value;
    };
    std::unique_ptr<Cell[]> m_cells;
    std::atomic<size_t> m_tail{0};
    size_t m_head = 0;
  };
} // namespace remix
