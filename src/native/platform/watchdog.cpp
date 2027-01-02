#include "platform/watchdog.h"
#include <algorithm>
#include <cstring>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <signal.h>
#endif

namespace remix::watch {
  Text &Text::operator<<(std::string_view text) {
    const size_t size = std::min(text.size(), sizeof(m_text) - m_size);
    std::memcpy(m_text + m_size, text.data(), size);
    m_size += size;
    return *this;
  }
  Text &Text::operator<<(uint64_t value) {
    char digits[20];
    size_t at = sizeof(digits);
    do
      digits[--at] = char('0' + value % 10);
    while (value /= 10);
    return *this << std::string_view(digits + at, sizeof(digits) - at);
  }
  Text &Text::hexadecimal(uint32_t value) {
    char digits[10] = {'0', 'x'};
    for (int i = 0; i < 8; ++i)
      digits[2 + i] = "0123456789ABCDEF"[value >> (28 - 4 * i) & 15];
    return *this << std::string_view(digits, sizeof(digits));
  }
  Text &Text::seconds(double value) {
    const auto tenths = uint64_t(std::max(value, 0.0) * 10 + .5);
    return *this << tenths / 10 << "." << tenths % 10 << " s";
  }

  void Watchdog::start(uint64_t now) {
    stop();
    m_started = now;
    m_hung = m_silent = 0;
    m_stacks.prepare();
    lookAtThreads(now);
  }
  void Watchdog::stop() {
    m_stacks.end();
    for (auto &known : m_known) {
#if defined(_WIN32)
      if (known.handle)
        CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(known.handle)));
#endif
      known = {};
    }
  }

  void Watchdog::lookAtThreads(uint64_t now) {
    for (uint32_t i = 0; i < threadCount; ++i) {
      auto &known = m_known[i];
      const auto &thread = threads[i];
      if (thread.state.load(std::memory_order_acquire) != Thread::Live)
        continue;
      const uint64_t id = thread.id.load(std::memory_order_relaxed);
      if (const uint32_t generation = thread.generation.load(std::memory_order_relaxed);
          generation != known.generation) {
#if defined(_WIN32)
        if (known.handle)
          CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(known.handle)));
#endif
        known = {.generation = generation};
#if defined(_WIN32)
        known.handle = uint64_t(
            reinterpret_cast<uintptr_t>(OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, DWORD(id))));
        // The number of a thread that is gone and was never opened.
        if (!known.handle && GetLastError() == ERROR_INVALID_PARAMETER)
          known.life = Life::Ended, known.endedAt = now;
#endif
      }
      if (known.life == Life::Ended)
        continue;
      bool ended = false;
#if defined(_WIN32)
      if (!known.handle)
        continue;
      const auto handle = reinterpret_cast<HANDLE>(uintptr_t(known.handle));
      const DWORD result = WaitForSingleObject(handle, 0);
      ended = result == WAIT_OBJECT_0;
      if (DWORD code = 0; ended && GetExitCodeThread(handle, &code))
        known.exitCode = code;
      known.life = result == WAIT_TIMEOUT ? Life::Exists : Life::Unknown;
#elif defined(__linux__)
      ended = syscall(SYS_tgkill, getpid(), id, 0) != 0 && errno == ESRCH;
      known.life = Life::Exists;
#else
      ended = pthread_kill(reinterpret_cast<pthread_t>(uintptr_t(id)), 0) == ESRCH;
      known.life = Life::Exists;
#endif
      if (ended)
        known.life = Life::Ended, known.endedAt = now;
    }
  }

  const Watchdog::Known *Watchdog::known(uint64_t thread) const {
    for (uint32_t i = 0; i < threadCount; ++i)
      if (threads[i].state.load(std::memory_order_acquire) == Thread::Live &&
          threads[i].id.load(std::memory_order_relaxed) == thread)
        return &m_known[i];
    return nullptr;
  }
  void Watchdog::name(uint64_t thread, Text &out) const {
    out << "thread " << thread;
    const auto *place = known(thread);
    out << " ("
        << (place ? threads[place - m_known].role.load(std::memory_order_relaxed) : "not one of ours, or a short one")
        << (place && place->life == Life::Ended ? ", which HAS ENDED)" : ")");
  }

  const char *Watchdog::trouble(uint64_t now) const {
    const auto old = [&](uint64_t then) { return since(std::max(then, m_started), now) >= limit; };
    const auto relaxed = std::memory_order_relaxed;
    if (presents.begun.load(std::memory_order_acquire) != presents.completed.load(std::memory_order_acquire) &&
        old(presents.begunAt.load(relaxed)))
      return "a call of Present does not come back";
    if (renderJob.busy.load(relaxed) && old(renderJob.since.load(relaxed)))
      return "the render thread does not finish its frame";
    for (const auto lock : {Lock::Api, Lock::Queue})
      if (const auto &holder = holders[size_t(lock)]; holder.thread.load(relaxed) && old(holder.since.load(relaxed)))
        return lock == Lock::Api ? "the API lock is not let go" : "the queue lock is not let go";
    return nullptr;
  }

  void Watchdog::look(uint64_t now, Text &out) {
    const auto relaxed = std::memory_order_relaxed;
    lookAtThreads(now);
    const uint64_t begun = presents.begun.load(relaxed), completed = presents.completed.load(relaxed),
                   jobs = renderJob.completed.load(relaxed);
    const char *why = trouble(now);
    if (m_hung && !why && (completed != m_completed || jobs != m_jobs)) {
      out << "[Stop] over after ";
      out.seconds(since(m_hungAt, now)) << ", pictures can come again\n";
      m_hung = 0;
    } else if (m_hung && !why)
      m_hung = 0; // only a lock was held
    if (why && !m_hung) {
      m_hung = now;
      // From the oldest thing that is still not done.
      m_hungAt = now;
      const auto from = [&](bool is, uint64_t then) {
        if (is)
          m_hungAt = std::min(m_hungAt, std::max(then, m_started));
      };
      from(begun != completed, presents.begunAt.load(relaxed));
      from(renderJob.busy.load(relaxed), renderJob.since.load(relaxed));
      for (const auto lock : {Lock::Api, Lock::Queue})
        from(holders[size_t(lock)].thread.load(relaxed) != 0, holders[size_t(lock)].since.load(relaxed));
      m_completed = completed;
      m_jobs = jobs;
      report(now, why, out);
      m_stacks.begin();
    } else if (m_stacks.active()) {
      // One thread each time, after the report is written. Not once it is over.
      if (m_hung || (m_silent && begun == m_begun))
        m_stacks.next(out);
      else
        m_stacks.end();
    }
    if (m_silent && begun != m_begun) {
      out << "[Stop] the host asks for pictures again, after ";
      out.seconds(since(m_silentAt, presents.begunAt.load(relaxed))) << "\n";
      m_silent = 0;
    }
    const uint64_t last = std::max(presents.completedAt.load(relaxed), m_started);
    if (!why && !m_silent && begun == completed && since(last, now) >= limit) {
      m_silent = now;
      m_silentAt = last;
      m_begun = begun;
      out << "[Stop] the host has not asked for a picture for ";
      out.seconds(since(last, now)) << (begun ? " (paused, minimised, loading or stuck in itself): nothing of "
                                                "OpenRemix is waited for\n"
                                              : " since this log began, it may still be loading\n");
      // A start that never gets to its first picture; a pause is no fault.
      if (!begun)
        m_stacks.begin();
    }
  }

  void Watchdog::report(uint64_t now, const char *why, Text &out) const {
    const auto relaxed = std::memory_order_relaxed;
    const auto ago = [&](uint64_t then) -> Text & { return out.seconds(since(then, now)); };
    out << "[Stop] " << why << ", for ";
    ago(m_hungAt) << " now. Present: " << presents.begun.load(relaxed) << " begun, " << presents.completed.load(relaxed)
                  << " completed\n";
    // Findings that need no reading between the lines.
    const bool busy = renderJob.busy.load(relaxed), waiting = renderJob.waiting.load(relaxed);
    for (uint32_t i = 0; i < threadCount; ++i) {
      const auto &thread = threads[i];
      if (thread.state.load(std::memory_order_acquire) != Thread::Live || m_known[i].life != Life::Ended ||
          !thread.ours.load(relaxed))
        continue;
      out << "[Stop] FOUND: " << thread.role.load(relaxed) << " (thread " << thread.id.load(relaxed)
          << ") ended without returning, during \"" << thread.step.load(relaxed) << "\"\n";
    }
    out << "[Stop] the render thread's frame: "
        << (!busy     ? "none, the last one is finished"
            : waiting ? "handed over, NOT TAKEN UP"
                      : "taken up, not finished");
    if (busy)
      out << ", for ", ago(renderJob.since.load(relaxed));
    out << "; " << renderJob.submitted.load(relaxed) << " handed over, " << renderJob.completed.load(relaxed)
        << " finished\n";
    out << "[Stop] the card: " << cardFrames.submitted.load(relaxed) << " frames given to it";
    if (cardFrames.submitted.load(relaxed))
      out << " (the last ", ago(cardFrames.submittedAt.load(relaxed)) << " ago)";
    out << ", " << cardFrames.finished.load(relaxed)
        << " known to be finished; seen when a later frame waits for them, the card is not asked now\n";
    out << "[Stop] locks: ";
    for (size_t i = 0; i < size_t(Lock::Count); ++i) {
      out << (i ? "; " : "") << lockNames[i] << " ";
      const uint64_t holder = holders[i].thread.load(relaxed);
      if (!holder) {
        out << "free";
        continue;
      }
      out << "held by ";
      name(holder, out);
      out << " for ";
      ago(holders[i].since.load(relaxed));
    }
    out << "\n";
    for (uint32_t i = 0; i < threadCount; ++i) {
      const auto &thread = threads[i];
      if (thread.state.load(std::memory_order_acquire) != Thread::Live)
        continue;
      const auto &known = m_known[i];
      out << "[Stop] thread " << thread.id.load(relaxed) << ", " << thread.role.load(relaxed) << ": ";
      if (known.life == Life::Ended) {
        out << "HAS ENDED, noticed ";
        ago(known.endedAt) << " ago";
        if (known.exitCode)
          out << ", exit code ", out.hexadecimal(known.exitCode);
      } else
        out << (known.life == Life::Exists ? "exists" : "exists or not: unknown");
      out << "; last step \"" << thread.step.load(relaxed) << "\" ";
      ago(thread.stepAt.load(relaxed)) << " ago; ";
      if (const char *waits = thread.waits.load(relaxed)) {
        out << (known.life == Life::Ended ? "was waiting for " : "waits for ") << waits << ", for ";
        ago(thread.waitsAt.load(relaxed));
      } else
        out << (known.life == Life::Ended ? "was not waiting for anything we know of"
                                          : "not in a wait we know of: working, or held up in its step");
      out << "\n";
    }
    if (const uint32_t others = withoutPlace.load(relaxed))
      out << "[Stop] " << uint64_t(others) << " more threads found no place in this list\n";
  }
} // namespace remix::watch
