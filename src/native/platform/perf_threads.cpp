#include "platform/perf_threads.h"
#include "platform/timing.h"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2 // from kernel32
#endif
#include <windows.h>
//
#include <psapi.h>
#else
#include <cstdio>
#include <ctime>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace remix::perf {
#if defined(_WIN32)
  namespace {
    double milliseconds(const FILETIME &kernel, const FILETIME &user) {
      const auto value = [](const FILETIME &time) { return uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime; };
      return double(value(kernel) + value(user)) / 1e4;
    }
  } // namespace
  double threadMilliseconds() {
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) && cycles ? tickMilliseconds(cycles) : -1;
  }
  ProcessorSampler::~ProcessorSampler() {
    for (auto *handle : m_handles)
      if (handle)
        CloseHandle(handle);
  }
  ProcessorSample ProcessorSampler::take(int64_t now) {
    ProcessorSample out{.at = now};
    FILETIME made, ended, kernel, user;
    for (int i = 0; i < MainThreadCount; ++i) {
      if (const uint64_t id = mainThreads[i].load(std::memory_order_relaxed); id != m_ids[i]) {
        if (m_handles[i])
          CloseHandle(m_handles[i]);
        m_handles[i] = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, DWORD(id));
        m_ids[i] = id;
      }
      out.ids[i] = m_ids[i];
      if (m_handles[i] && GetThreadTimes(m_handles[i], &made, &ended, &kernel, &user))
        out.threads[i] = milliseconds(kernel, user);
    }
    if (GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user))
      out.process = milliseconds(kernel, user);
    PROCESS_MEMORY_COUNTERS memory{.cb = sizeof(memory)};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
      if (memory.PageFaultCount)
        out.faults = memory.PageFaultCount;
      if (memory.WorkingSetSize)
        out.memory = int64_t(memory.WorkingSetSize);
    }
    return out;
  }
#else
  namespace {
    double read(clockid_t clock) {
      timespec time{};
      return clock_gettime(clock, &time) ? -1 : double(time.tv_sec) * 1e3 + double(time.tv_nsec) / 1e6;
    }
  } // namespace
  double threadMilliseconds() { return read(CLOCK_THREAD_CPUTIME_ID); }
  ProcessorSampler::~ProcessorSampler() = default;
  ProcessorSample ProcessorSampler::take(int64_t now) {
    ProcessorSample out{.at = now, .process = read(CLOCK_PROCESS_CPUTIME_ID)};
#if defined(__linux__)
    // The clock of a thread by its number: see clock_getcpuclockid(3) and the kernel's CPUCLOCK_SCHED.
    for (int i = 0; i < MainThreadCount; ++i)
      if ((out.ids[i] = mainThreads[i].load(std::memory_order_relaxed)))
        out.threads[i] = read(clockid_t(~unsigned(out.ids[i]) << 3 | 6));
    if (auto *file = std::fopen("/proc/self/statm", "r")) {
      long long all = 0, resident = 0;
      if (std::fscanf(file, "%lld %lld", &all, &resident) == 2)
        out.memory = int64_t(resident) * sysconf(_SC_PAGESIZE);
      std::fclose(file);
    }
#endif
    if (rusage use{}; !getrusage(RUSAGE_SELF, &use))
      out.faults = use.ru_minflt + use.ru_majflt;
    return out;
  }
#endif
} // namespace remix::perf
