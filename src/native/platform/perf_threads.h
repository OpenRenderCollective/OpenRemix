#pragma once
#include <atomic>
#include <cstdint>

// Processor time against wall time: a thread that was ready and did not get a
// processor, or slept where we know of no wait, shows as the difference.
namespace remix::perf {
  // The two threads that make a frame, by watch::threadId; 0: none yet.
  enum MainThread : uint8_t { HostThread, RenderingThread, MainThreadCount };
  inline std::atomic<uint64_t> mainThreads[MainThreadCount];

  // The processor time the calling thread has had, in milliseconds; below 0
  // where the system does not say it exactly (Wine, which leaves
  // QueryThreadCycleTime out). A few hundred nanoseconds.
  double threadMilliseconds();

  // The same from outside, in steps of 10 to 16 ms, for the whole process.
  // Milliseconds since each began; below 0: not known.
  struct ProcessorSample {
    int64_t at = 0; // steady clock, nanoseconds
    double threads[MainThreadCount] = {-1, -1};
    uint64_t ids[MainThreadCount] = {};
    double process = -1;
    int64_t faults = -1; // page faults, those without the disk too
    int64_t memory = -1; // bytes of main memory the process has in use
  };
  // On the log's thread.
  class ProcessorSampler {
  public:
    ProcessorSampler() = default;
    ~ProcessorSampler();
    ProcessorSampler(const ProcessorSampler &) = delete;
    ProcessorSampler &operator=(const ProcessorSampler &) = delete;
    ProcessorSample take(int64_t now);

  private:
    [[maybe_unused]] uint64_t m_ids[MainThreadCount] = {};
    [[maybe_unused]] void *m_handles[MainThreadCount] = {};
  };
} // namespace remix::perf
