#include "platform/perf_log.h"
#include "platform/event_queue.h"
#include "platform/log_file.h"
#include "platform/perf_collector.h"
#include "platform/watchdog.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <chrono>
#include <ctime>
#include <mutex>
#include <thread>

namespace remix::perf {
  // The file's end is a line that is written over: every two seconds the
  // state of the running stretch, so a program that dies leaves its last
  // seconds. The next finished line takes its place.
  struct Log::Writer {
    EventQueue<Event, 2048> queue;
    LogFile file;
    // Whoever writes: this thread or the watchdog. Nothing in between can
    // block for longer than the disk does, or needs the heap.
    std::atomic<bool> writing{false};
    std::atomic<uint64_t> end{0}, longest{0}; // of the finished lines, and of the file
    int64_t zone = 0;                         // local time less universal time, seconds
    std::thread thread, watcher;
    std::mutex mutex; // the threads' sleep, stop and flush; not taken by push
    std::condition_variable wake, flushed;
    watch::Watchdog watchdog;
    watch::Text said, stampedText; // the watchdog's
    bool stopping = false;
    uint64_t asked = 0, done = 0; // flushes

    // Without the C library, whose local time takes a lock and memory.
    struct Stamp {
      char text[24]; // "[hh:mm:ss.mmm] "
      size_t size;
    };
    Stamp stamp() const {
      const auto now =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
              .count() +
          zone * 1000;
      constexpr int64_t day = 86'400'000;
      const auto time = uint32_t((now % day + day) % day);
      Stamp out{"[00:00:00.000] ", 15};
      const auto put = [&](size_t at, uint32_t value, size_t digits) {
        for (; digits; value /= 10)
          out.text[at + --digits] = char('0' + value % 10);
      };
      put(1, time / 3'600'000, 2), put(4, time / 60'000 % 60, 2), put(7, time / 1000 % 60, 2), put(10, time % 1000, 3);
      return out;
    }
    static int64_t localLessUniversal() {
      const std::time_t time = std::time(nullptr);
      std::tm local{}, universal{};
#if defined(_WIN32)
      localtime_s(&local, &time);
      gmtime_s(&universal, &time);
#else
      localtime_r(&time, &local);
      gmtime_r(&time, &universal);
#endif
      int64_t seconds = (local.tm_hour - universal.tm_hour) * 3600 + (local.tm_min - universal.tm_min) * 60;
      const int days = local.tm_yday - universal.tm_yday; // or a year's end between them
      return seconds + (days == 0 ? 0 : days == 1 || days < -1 ? 86400 : -86400);
    }
    std::string stamped(const Line &line) const {
      const auto time = stamp();
      return std::string(time.text, time.size) + (line.warning ? "warn:  " : "info:  ") + line.text;
    }
    // Finished lines in the place of the running one, then a new running line.
    // Needs no memory; false when the other thread keeps the file.
    bool put(std::string_view lines, std::string_view last) {
      for (int tries = 0; writing.exchange(true, std::memory_order_acquire); ++tries) {
        if (tries == 500)
          return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      uint64_t at = end;
      file.write(at, lines.data(), lines.size());
      end = at += lines.size();
      file.write(at, last.data(), last.size());
      at += last.size();
      // Spaces over what is left of a longer line there before.
      longest = std::max<uint64_t>(longest, at + 1);
      static constexpr auto spaces = [] {
        std::array<char, 512> out{};
        out.fill(' ');
        return out;
      }();
      while (at + 1 < longest) {
        const auto size = std::min<uint64_t>(longest - 1 - at, spaces.size());
        file.write(at, spaces.data(), size);
        at += size;
      }
      file.write(at, "\n", 1);
      writing.store(false, std::memory_order_release);
      return true;
    }
    void write(const std::vector<Line> &lines, const Line &last) {
      std::string text;
      for (const auto &line : lines)
        text += stamped(line) + "\n";
      while (!put(text, stamped(last)))
        ;
    }
    // On a thread of its own: the one above needs the heap for every line, and
    // hangs with it. From here on nothing is allocated.
    void watch() {
      const watch::Enter here("the watchdog");
      for (;;) {
        {
          std::unique_lock lock(mutex);
          if (wake.wait_for(lock, std::chrono::milliseconds(250), [&] { return stopping; }))
            return;
        }
        watch::step("looking");
        watchdog.look(ticks(), said);
        if (said.view().empty())
          continue;
        stampedText.clear();
        const auto time = stamp();
        for (auto rest = said.view(); !rest.empty();) {
          const size_t size = std::min(rest.find('\n'), rest.size() - 1) + 1;
          stampedText << std::string_view(time.text, time.size) << "warn:  " << rest.substr(0, size);
          rest.remove_prefix(size);
        }
        if (put(stampedText.view(), {}))
          said.clear(); // else once more, with what comes then
      }
    }
    void run(Log &log) {
      const watch::Enter here("the writer of this log");
      Collector collector;
      ProcessorSampler sampler;
      int64_t written = 0;
      for (;;) {
        uint64_t flushes;
        bool stop;
        {
          std::unique_lock lock(mutex);
          wake.wait_for(lock, std::chrono::milliseconds(100), [&] { return stopping || asked != done; });
          stop = stopping;
          watch::step("taking in what the frames handed over");
          flushes = asked;
        }
        for (Event event; queue.pop(event);)
          collector.take(std::move(event));
        watch::step("putting together and writing its lines");
        const int64_t time = now();
        collector.addSample(sampler.take(time));
        const auto lines = collector.advance(time, log.m_detailed.load(std::memory_order_relaxed), log.m_lost.load());
        if (stop)
          write(lines, {collector.summary(time)});
        else if (!lines.empty() || flushes != done || time - written >= 2'000'000'000) {
          write(lines, {collector.soFar(time)});
          written = time;
        }
        {
          std::lock_guard lock(mutex);
          done = flushes;
        }
        flushed.notify_all();
        if (stop)
          return;
      }
    }
  };

  bool Log::start(const std::filesystem::path &path) {
    stop();
    if (!m_writer)
      m_writer = new Writer;
    auto &w = *m_writer;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    // The run before this one is kept: after a crash the game is usually started again.
    auto previous = path;
    previous.replace_extension(".previous" + path.extension().string());
    std::filesystem::rename(path, previous, error);
    if (!w.file.open(path))
      return false;
    w.zone = Writer::localLessUniversal();
    w.end = w.longest = 0;
    w.stopping = false;
    w.asked = w.done = 0;
    for (Event event; w.queue.pop(event);) // of a run that has ended
      ;
    m_lost = 0;
    w.watchdog.start(ticks());
    (void)tickMilliseconds(1); // measures the clock's rate, once
    w.said.clear();
    w.thread = std::thread([this, &w] { w.run(*this); });
    w.watcher = std::thread([&w] { w.watch(); });
    m_running = true;
    stepSink = [](const Step &step) { log().push(step); };
    return true;
  }

  void Log::stop() {
    if (!m_running.exchange(false))
      return;
    stepSink = nullptr;
    {
      std::lock_guard lock(m_writer->mutex);
      m_writer->stopping = true;
    }
    m_writer->wake.notify_all();
    m_writer->watcher.join();
    m_writer->thread.join();
    m_writer->watchdog.stop();
    m_writer->file.close();
  }

  void Log::push(Event &&event) {
    if (running() && !m_writer->queue.push(std::move(event)))
      m_lost.fetch_add(1, std::memory_order_relaxed);
  }

  void Log::flush() {
    if (!running())
      return;
    std::unique_lock lock(m_writer->mutex);
    const uint64_t mine = ++m_writer->asked;
    m_writer->wake.notify_all();
    m_writer->flushed.wait_for(lock, std::chrono::seconds(1), [&] { return m_writer->done >= mine; });
  }

  Log &log() {
    static Log *self = new Log; // never destroyed: threads may still hand over events at exit
    return *self;
  }
  const char *version() { return OPENREMIX_VERSION; }
} // namespace remix::perf
