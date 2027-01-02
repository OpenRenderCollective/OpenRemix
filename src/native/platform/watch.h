#pragma once
#include "platform/perf_switch.h"
#include "platform/timing.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <utility>
#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId();
#elif defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#else
#include <pthread.h>
#endif

// What every thread of ours is doing, for the watchdog of the performance log
// (platform/watchdog.h), which writes it down when no picture comes any more.
// A thread says who it is, what it has begun and what it waits for; the locks
// that everything goes through say who holds them. All of it is atomics in
// memory that is there from the start: nothing here allocates or waits, and it
// can be read while the threads hang or are gone. Steps, waits and holders are
// noted only while the log is on. Which threads there are, and the few counters
// of frames, are kept always, so that the log can be switched on at any time and
// they fit together. Header-only, so that a
// library with such a thread needs nothing else of the log.
namespace remix::watch {
  inline uint64_t threadId() {
#if defined(_WIN32)
    return GetCurrentThreadId();
#elif defined(__linux__)
    thread_local const uint64_t id = uint64_t(syscall(SYS_gettid));
    return id;
#else
    return uint64_t(reinterpret_cast<uintptr_t>(pthread_self()));
#endif
  }

  struct Thread {
    enum State : uint32_t { Free, Claimed, Live };
    std::atomic<uint32_t> state{Free};
    std::atomic<uint32_t> generation{0}; // one more for each thread that had this place
    std::atomic<uint64_t> id{0};
    std::atomic<bool> ours{false}; // it should end only by returning
    // Names are literals. The times are ticks().
    std::atomic<const char *> role{nullptr}, step{nullptr}, waits{nullptr};
    std::atomic<uint64_t> stepAt{0}, waitsAt{0};
  };
  inline constexpr uint32_t threadCount = 64;
  inline Thread threads[threadCount];
  inline std::atomic<uint32_t> withoutPlace{0}; // threads there was no room for
  inline constinit thread_local Thread *self = nullptr;

  inline void step(const char *name) {
    if (auto *thread = self; thread && perf::on()) {
      thread->stepAt.store(ticks(), std::memory_order_relaxed);
      thread->step.store(name, std::memory_order_relaxed);
    }
  }
  // The calling thread for the rest of its life (a thread of the host).
  inline void enter(const char *role, bool ours = false) {
    if (self)
      return;
    for (auto &thread : threads) {
      uint32_t expected = Thread::Free;
      if (!thread.state.compare_exchange_strong(expected, Thread::Claimed, std::memory_order_acquire))
        continue;
      thread.id.store(threadId(), std::memory_order_relaxed);
      thread.ours.store(ours, std::memory_order_relaxed);
      thread.role.store(role, std::memory_order_relaxed);
      thread.waits.store(nullptr, std::memory_order_relaxed);
      thread.generation.fetch_add(1, std::memory_order_relaxed);
      thread.stepAt.store(ticks(), std::memory_order_relaxed);
      thread.step.store("started, or before the log was switched on", std::memory_order_relaxed);
      self = &thread;
      thread.state.store(Thread::Live, std::memory_order_release);
      return;
    }
    withoutPlace.fetch_add(1, std::memory_order_relaxed);
  }
  // A thread of ours, at the top of its function. One that ends without
  // returning from there keeps its place, and is reported as gone.
  class Enter {
  public:
    explicit Enter(const char *role) : m_mine(!self) {
      if (m_mine)
        enter(role, true);
    }
    ~Enter() {
      if (m_mine && self)
        std::exchange(self, nullptr)->state.store(Thread::Free, std::memory_order_release);
    }
    Enter(const Enter &) = delete;
    Enter &operator=(const Enter &) = delete;

  private:
    bool m_mine;
  };
  // Around anything that can block: what the thread waits for.
  class Wait {
  public:
    explicit Wait(const char *what) : m_thread(perf::on() ? self : nullptr) {
      if (!m_thread)
        return;
      m_before = m_thread->waits.load(std::memory_order_relaxed);
      m_since = m_thread->waitsAt.load(std::memory_order_relaxed);
      m_thread->waitsAt.store(ticks(), std::memory_order_relaxed);
      m_thread->waits.store(what, std::memory_order_relaxed);
    }
    ~Wait() {
      if (!m_thread)
        return;
      m_thread->waits.store(m_before, std::memory_order_relaxed);
      m_thread->waitsAt.store(m_since, std::memory_order_relaxed);
    }
    Wait(const Wait &) = delete;
    Wait &operator=(const Wait &) = delete;

  private:
    Thread *m_thread;
    const char *m_before = nullptr;
    uint64_t m_since = 0;
  };

  enum class Lock : uint8_t { Api, Queue, Handoff, Compile, Pipelines, Count };
  inline constexpr const char *lockNames[size_t(Lock::Count)] = {"the API lock", "the queue lock",
                                                                 "the render thread's handoff",
                                                                 "the compile workers' list", "the pipeline store"};
  struct Holder {
    std::atomic<uint64_t> thread{0}, since{0}; // 0: free
    void taken() {
      if (!perf::on())
        return;
      since.store(ticks(), std::memory_order_relaxed);
      thread.store(threadId(), std::memory_order_relaxed);
    }
    void released() {
      if (thread.load(std::memory_order_relaxed)) // (taken while the log was on)
        thread.store(0, std::memory_order_relaxed);
    }
  };
  inline Holder holders[size_t(Lock::Count)];

  // std::mutex or std::recursive_mutex that says who holds it.
  template <class M> class Mutex {
  public:
    explicit Mutex(Lock lock) : m_lock(lock) {}
    void lock() {
      if (!m_mutex.try_lock()) {
        Wait wait(lockNames[size_t(m_lock)]);
        m_mutex.lock();
      }
      taken();
    }
    bool try_lock() {
      if (!m_mutex.try_lock())
        return false;
      taken();
      return true;
    }
    void unlock() {
      if (!--m_depth)
        holders[size_t(m_lock)].released();
      m_mutex.unlock();
    }

  private:
    void taken() {
      if (!m_depth++)
        holders[size_t(m_lock)].taken();
    }
    M m_mutex;
    const Lock m_lock;
    uint32_t m_depth = 0; // the holder's
  };
  // The same for a std::mutex with condition variables.
  class UniqueLock {
  public:
    UniqueLock(std::mutex &mutex, Lock lock) : m_lock(mutex, std::try_to_lock), m_holder(holders[size_t(lock)]) {
      if (!m_lock) {
        Wait wait(lockNames[size_t(lock)]);
        m_lock.lock();
      }
      m_holder.taken();
    }
    ~UniqueLock() { m_holder.released(); }
    UniqueLock(const UniqueLock &) = delete;
    UniqueLock &operator=(const UniqueLock &) = delete;
    template <class Ready> void wait(std::condition_variable &condition, const char *what, Ready &&ready) {
      if (ready())
        return;
      Wait wait(what);
      m_holder.released();
      condition.wait(m_lock, ready);
      m_holder.taken();
    }

  private:
    std::unique_lock<std::mutex> m_lock;
    Holder &m_holder;
  };

  // The host's calls of Present.
  struct Presents {
    std::atomic<uint64_t> begun{0}, begunAt{0}, completed{0}, completedAt{0};
  };
  inline Presents presents;
  class Presenting {
  public:
    Presenting() {
      enter("the caller of Present");
      step("Present");
      presents.begunAt.store(ticks(), std::memory_order_relaxed);
      presents.begun.fetch_add(1, std::memory_order_release);
    }
    ~Presenting() {
      step("back in the host");
      presents.completedAt.store(ticks(), std::memory_order_relaxed);
      presents.completed.fetch_add(1, std::memory_order_release);
    }
    Presenting(const Presenting &) = delete;
    Presenting &operator=(const Presenting &) = delete;
  };
  // The frame handed to the render thread.
  struct RenderJob {
    std::atomic<bool> waiting{false}, busy{false}; // not taken up yet; not finished
    std::atomic<uint64_t> submitted{0}, completed{0}, since{0};
  };
  inline RenderJob renderJob;
  // Frames given to the card, and those a fence has shown to be finished.
  struct CardFrames {
    std::atomic<uint64_t> submitted{0}, submittedAt{0}, finished{0}, finishedAt{0};
    std::atomic<uint64_t> slots[8]{};
    void submit(uint32_t slot) {
      slots[slot % 8].store(submitted.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      submittedAt.store(ticks(), std::memory_order_relaxed);
    }
    void finish(uint32_t slot) {
      const uint64_t frame = slots[slot % 8].load(std::memory_order_relaxed);
      if (frame <= finished.load(std::memory_order_relaxed))
        return;
      finished.store(frame, std::memory_order_relaxed);
      finishedAt.store(ticks(), std::memory_order_relaxed);
    }
  };
  inline CardFrames cardFrames;
} // namespace remix::watch
