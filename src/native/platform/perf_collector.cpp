#include "platform/perf_collector.h"
#include "platform/perf_text.h"
#include <cmath>

namespace remix::perf {
  namespace {
    double seconds(int64_t from, int64_t to) { return double(to - from) / 1e9; }

    void add(HostFrame &sum, const HostFrame &f) {
      sum.total += f.total;
      sum.requests += f.requests;
      sum.mutex += f.mutex;
      sum.present += f.present;
      sum.sleep += f.sleep;
      sum.mods += f.mods;
      sum.after += f.after;
      sum.interval += f.interval;
      sum.wait += f.wait;
      sum.api += f.api;
      sum.renderThread = f.renderThread;
      auto &to = sum.waited;
      const auto &from = f.waited;
      to.render += from.render;
      to.setup += from.setup;
      to.scene += from.scene;
      to.fence += from.fence;
      to.acquire += from.acquire;
      to.queueLock += from.queueLock;
      to.record += from.record;
      to.submit += from.submit;
      to.queuePresent += from.queuePresent;
    }

    // "p50=1.00 p95=... max=... avg=...", or n/a without a measurement.
    std::string fields(const Distribution &d) {
      return d.count ? format("p50=%.2f p95=%.2f p99=%.2f max=%.2f avg=%.2f", d.p50, d.p95, d.p99, d.maximum, d.average)
                     : "n/a";
    }

    // Where the frame time went on the processor: sums over the calls.
    struct Processor {
      double game = 0, calls = 0; // the host's thread: its own work, and OpenRemix's within it
      double render = 0;          // the render thread's work, without its waits
      double screen = 0;          // acquiring and presenting: the screen, or the driver
      double sleep = 0, card = 0; // the low latency wait; waiting for the card to finish a frame
      explicit Processor(const HostFrame &f) {
        const auto &r = f.waited;
        screen = r.acquire + r.queuePresent;
        sleep = f.sleep;
        card = r.fence;
        const double waits = screen + r.fence + r.queueLock;
        const double call = f.total - f.sleep - (f.renderThread ? f.wait : waits);
        game = std::max(0.0, f.interval - f.total - f.api);
        calls = std::max(0.0, call) + f.api;
        render = f.renderThread ? std::max(0.0, r.render - waits) : 0;
      }
      double host() const { return game + calls; }
    };
  } // namespace

  CallSums CallSums::current() {
    CallSums out;
    for (uint32_t i = 0; i < callCount; ++i)
      out.calls[i] = {callTotals[i].calls.load(std::memory_order_relaxed),
                      callTotals[i].nanoseconds.load(std::memory_order_relaxed)};
    return out;
  }

  StepSums StepSums::current() {
    StepSums out;
    for (size_t i = 0; i < causeCount; ++i)
      out.causes[i] = {stepTotals[i].count.load(std::memory_order_relaxed),
                       stepTotals[i].nanoseconds.load(std::memory_order_relaxed),
                       stepTotals[i].bytes.load(std::memory_order_relaxed)};
    return out;
  }

  void PassTimes::put(Table &table, const std::map<std::string, double> &frame, size_t samples) {
    for (const auto &[name, milliseconds] : frame) {
      auto &values = table[name];
      values.resize(samples); // the frames before that did not have it
      values.back() = float(milliseconds);
    }
  }
  void PassTimes::add(const gpu::FrameTimings &frame) {
    frames.push_back(float(frame.frameMilliseconds));
    truncated += frame.truncated;
    std::vector<std::string> names;
    std::map<std::string, double> passes, gaps;
    double sum = 0;
    for (const auto &pass : frame.passes) {
      names.push_back(shortName(pass.name));
      passes[names.back()] += pass.selfMilliseconds;
    }
    passes["NoPass"] = frame.untimedMilliseconds;
    for (const auto &gap : frame.gaps) {
      // Together the gaps are all the time that no innermost pass covers.
      sum -= gap.milliseconds;
      const auto side = [&](uint32_t pass, const char *edge) {
        return pass != gpu::noPass                              ? names[pass]
               : gap.parent == gpu::noPass                      ? std::string("Frame") + edge
               : names[gap.parent] == "PathTracerBetweenPasses" ? std::string("PathTracer") + edge
                                                                : names[gap.parent] + edge;
      };
      gaps[side(gap.after, "Start") + ">" + side(gap.before, "End")] += gap.milliseconds;
    }
    sums.push_back(float(std::max(0.0, sum + frame.frameMilliseconds)));
    put(m_passes, passes, frames.size());
    put(m_gaps, gaps, frames.size());
  }
  std::vector<std::pair<const std::string *, Distribution>> PassTimes::sorted(const Table &table) const {
    std::vector<std::pair<const std::string *, Distribution>> sorted;
    for (const auto &[name, values] : table) {
      auto all = values;
      all.resize(frames.size());
      sorted.emplace_back(&name, distribution(std::move(all)));
    }
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](auto &a, auto &b) { return a.second.average > b.second.average; });
    return sorted;
  }
  std::string PassTimes::largest(size_t most) const {
    const auto sorted = this->sorted(m_passes);
    std::string text;
    std::vector<float> rest(frames.size());
    for (size_t i = 0; i < sorted.size(); ++i) {
      const auto &[name, d] = sorted[i];
      if (i < most)
        text += *name + format("=%.2f/%.2f ", d.p50, d.p95);
      else // frame by frame: medians do not add up
        for (size_t f = 0; const float value : m_passes.at(*name))
          rest[f++] += value;
    }
    const auto d = distribution(std::move(rest));
    return text +
           format("| the other %zu together %.2f/%.2f", sorted.size() - std::min(most, sorted.size()), d.p50, d.p95);
  }
  std::string PassTimes::rows(const Table &table, size_t most) const {
    const auto sorted = this->sorted(table);
    std::string text;
    for (size_t i = 0; i < std::min(most, sorted.size()); ++i) {
      const auto &d = sorted[i].second;
      text += (i ? " " : "") + *sorted[i].first + format("=%.3f/%.3f/%.3f", d.p50, d.p95, d.maximum);
    }
    double rest = 0;
    for (size_t i = most; i < sorted.size(); ++i)
      rest += sorted[i].second.average;
    if (sorted.size() > most)
      text += format(" | %zu smaller ones, together %.3f on average", sorted.size() - most, rest);
    return text;
  }

  void Histogram::add(double milliseconds) {
    const double bin = std::log(std::max(milliseconds, .01) / .01) / std::log(1.01);
    ++m_bins[std::min(m_bins.size() - 1, size_t(bin))];
    ++m_count;
    m_sum += milliseconds;
    m_maximum = std::max(m_maximum, milliseconds);
  }
  Distribution Histogram::distribution() const {
    Distribution out;
    out.count = size_t(m_count);
    if (!m_count)
      return out;
    const auto value = [&](size_t bin) { return std::min(m_maximum, .01 * std::pow(1.01, double(bin) + .5)); };
    const auto at = [&](double q) {
      const auto rank = std::min(m_count - 1, uint64_t(q * double(m_count)));
      uint64_t below = 0;
      for (size_t i = 0; i < m_bins.size(); ++i)
        if ((below += m_bins[i]) > rank)
          return value(i);
      return m_maximum;
    };
    out.p50 = at(.5), out.p95 = at(.95), out.p99 = at(.99);
    out.maximum = m_maximum;
    out.average = m_sum / double(m_count);
    for (size_t i = 0; i < m_bins.size(); ++i)
      if (m_bins[i] && value(i) > 1.5 * out.p50) {
        out.slow += m_bins[i];
        out.lost += m_bins[i] * (value(i) - out.p50);
      }
    return out;
  }

  Limit limitOf(const Window &window) {
    Limit out;
    if (!window.calls)
      return out;
    const double n = double(window.calls);
    const Processor p(window.host);
    out.frame = window.host.interval / n;
    out.processor = std::max(p.host(), p.render) / n;
    const auto busy = distribution(window.busy), idle = distribution(window.idle);
    if (busy.count && idle.count) {
      out.busy = busy.average / std::max(busy.average + idle.average, 1e-9);
      out.idle = idle.average;
    }
    if (out.busy >= .9) {
      out.name = "GPU-bound";
      return out;
    }
    // The card has time to spare (or cannot be read): the longest of what the
    // frame goes through on the processor's side.
    double most = 0;
    const auto consider = [&](double milliseconds, const char *name) {
      if (milliseconds > most) {
        most = milliseconds;
        out.name = name;
      }
    };
    consider(p.host(), p.game >= p.calls ? "CPU-bound (the game)" : "CPU-bound (the game's calls into OpenRemix)");
    consider(p.render, "CPU-bound (OpenRemix's render thread)");
    consider(p.screen, "held by presenting (the screen or the driver)");
    consider(p.sleep, "held by the low latency wait");
    if (out.busy < 0)
      consider(p.card, "waiting for the card");
    return out;
  }

  void Collector::take(Event &&event) {
    if (const auto *picture = std::get_if<Picture>(&event))
      addPicture(*picture);
    else if (const auto *frame = std::get_if<Frame>(&event))
      addFrame(*frame);
    else if (const auto *step = std::get_if<Step>(&event))
      m_spikes.addStep(*step);
    else if (const auto *passes = std::get_if<Passes>(&event)) {
      if (passes->timings) {
        m_window.passes.add(*passes->timings);
        m_detail.passes.add(*passes->timings);
        m_spikes.addPasses(*passes->timings);
      }
    } else if (auto *note = std::get_if<Note>(&event)) {
      if (note->standing)
        m_inactive = note->text;
      m_lines.push_back({note->standing ? "[Settings] asked for, not in effect: " +
                                              (note->text.empty() ? "nothing (all in effect)" : note->text)
                                        : std::move(note->text),
                         note->warning});
    }
  }

  void Collector::addPicture(const Picture &picture) {
    for (auto *w : {&m_window, &m_detail})
      ++w->pictures[picture.kind];
    if (picture.kind == Picture::Repeated)
      m_spikes.addRepeated();
    if (picture.kind != Picture::Rendered)
      return;
    ++m_rendered;
    const int64_t before = std::exchange(m_lastRendered, picture.at);
    if (!before)
      return;
    const double interval = double(picture.at - before) / 1e6;
    m_all.add(interval);
    m_spikes.addPicture(picture, interval);
    for (auto *w : {&m_window, &m_detail})
      w->intervals.push_back(float(interval));
  }

  void Collector::addFrame(const Frame &frame) {
    const bool changed = !(frame.work == [&] {
      auto same = m_work;
      same.lit = frame.work.lit; // these move from frame to frame
      same.cacheHits = frame.work.cacheHits;
      same.cacheEntries = frame.work.cacheEntries;
      same.lights = frame.work.lights;
      same.activeLights = frame.work.activeLights;
      same.instances = frame.work.instances;
      return same;
    }());
    m_work = frame.work;
    m_memory = frame.memory;
    m_spikes.addFrame(frame.host);
    m_window.parts.add(m_spikes.newest());
    if (m_memory.used > m_memoryPeak.used)
      m_memoryPeak = m_memory;
    const auto &card = frame.host.waited.card;
    for (auto *w : {&m_window, &m_detail}) {
      if (w->calls++)
        w->workChanges += changed;
      else
        w->firstFrame = frame.host.waited.frame;
      w->lastFrame = frame.host.waited.frame;
      add(w->host, frame.host);
      if (card.measured) {
        w->busy.push_back(float(card.busy));
        (card.passesTimed ? w->timed : w->untimed).push_back(float(card.busy));
      }
      if (card.idleMeasured)
        w->idle.push_back(float(card.idle));
      if (frame.work.lit >= 0)
        w->lit.add(frame.work.lit);
      if (frame.work.cacheHits >= 0)
        w->cacheHits.add(frame.work.cacheHits);
      w->instances.add(double(frame.work.instances));
      w->activeLights.add(frame.work.activeLights);
    }
  }

  std::string Collector::workText(const Window &window) const {
    const auto &w = m_work;
    std::string text = format("render %ux%u -> %ux%u %s%s%s, ", w.renderWidth, w.renderHeight, w.outputWidth,
                              w.outputHeight, w.upscaler, w.mode[0] ? " " : "", w.mode);
    text += window.lit.count ? format("%.1f%% of the pixels lit, %u bounces, ", 100 * window.lit.mean(), w.bounces)
                             : "pixels lit n/a, bounces n/a, ";
    text += format("%u of %u lights active, %llu %s, V-Sync %s", w.activeLights, w.lights,
                   (unsigned long long)w.instances, w.unit, w.vsync ? "on" : "off");
    if (window.workChanges)
      text += format(", CHANGED %u times in this stretch (the last is shown)", window.workChanges);
    return text;
  }

  namespace {
    std::string limitText(const Limit &limit) {
      std::string text = limit.name.empty() ? "limit n/a" : limit.name;
      text += limit.busy >= 0
                  ? format(": the card had work %.1f%% of the wall time (not how full it was) and nothing to "
                           "do for %.2f ms a frame",
                           100 * limit.busy, limit.idle)
                  : ": the card's work n/a";
      return text +
             format("; the busier processor thread worked %.2f of a frame's %.2f ms", limit.processor, limit.frame);
    }
    std::string memoryText(const CardMemory &memory) {
      return memory.allowed ? format("card memory %.0f of %.0f MiB", double(memory.used) / 1048576,
                                     double(memory.allowed) / 1048576)
                            : "card memory n/a";
    }
    std::string otherPictures(const Window &window) {
      return format("other pictures: generated %llu, shown twice %llu, repeated while preparing %llu",
                    (unsigned long long)window.pictures[Picture::Generated],
                    (unsigned long long)window.pictures[Picture::Copied],
                    (unsigned long long)window.pictures[Picture::Repeated]);
    }
    // Our own work that can hold up a frame, on any thread.
    std::string stepsText(const Window &window) {
      static constexpr const char *names[causeCount] = {
          "shader compiles", "memory allocations", "memory freed", "mod loads", "", "swapchains made"};
      const auto current = StepSums::current();
      std::string text;
      for (size_t i = 0; i < causeCount; ++i) {
        const auto &a = window.steps.causes[i], &b = current.causes[i];
        if (Cause(i) == Cause::Present || b.count == a.count)
          continue;
        text += format("%s%s %llu, %.0f ms", text.empty() ? "" : "; ", names[i],
                       (unsigned long long)(b.count - a.count), double(b.nanoseconds - a.nanoseconds) / 1e6);
        if (b.bytes > a.bytes)
          text += format(", %.0f MiB", double(b.bytes - a.bytes) / 1048576);
      }
      return "on all threads, time summed, not wall time: " + (text.empty() ? "nothing" : text);
    }
    // Means over the calls of Present, wall time. The render thread works
    // beside the host's, so the two do not add up to the frame.
    std::string processorText(const Window &window) {
      if (!window.calls)
        return "processor n/a";
      const double n = double(window.calls);
      const auto &h = window.host;
      const auto &r = h.waited;
      const Processor p(h);
      std::string text =
          format("host thread, mean wall ms a frame: game %.2f, calls into OpenRemix %.2f", p.game / n, p.calls / n);
      if (h.renderThread)
        text += format(", waiting for the render thread %.2f", h.wait / n);
      text += format(
          ", low latency wait %.2f | %s: work %.2f (scene %.2f, record %.2f, submit %.2f, the rest %.2f), "
          "waiting for the card %.2f, for a screen image %.2f, in present %.2f, for the queue %.2f",
          h.sleep / n, h.renderThread ? "render thread" : "of those calls, rendering",
          std::max(0.0, r.render - r.fence - r.acquire - r.queuePresent - r.queueLock) / n, r.scene / n, r.record / n,
          r.submit / n,
          std::max(0.0, r.render - r.fence - r.acquire - r.queuePresent - r.queueLock - r.scene - r.record - r.submit) /
              n,
          r.fence / n, r.acquire / n, r.queuePresent / n, r.queueLock / n);
      return text;
    }
  } // namespace

  std::string Collector::perfText(const Window &window, int64_t now) const {
    const auto frames = distribution(window.intervals);
    const double wall = seconds(window.began, now);
    std::string text = limitText(limitOf(window));
    if (m_work.vsync)
      text += " (V-Sync is on: a frame's wait for the screen counts as the card's work)";
    text += format(" | %.0f s, %llu %s frames, %.1f fps, frame ms p50/p95/p99 ", wall,
                   (unsigned long long)window.pictures[Picture::Rendered], m_work.renderer,
                   double(window.pictures[Picture::Rendered]) / std::max(wall, 1e-9));
    text += frames.count ? format("%.1f/%.1f/%.1f, max %.1f (wall time between presented pictures); %zu slow frames "
                                  "(over 1.5 x p50) lost %.0f ms",
                                  frames.p50, frames.p95, frames.p99, frames.maximum, frames.slow, frames.lost)
                         : "n/a";
    text += " | " + otherPictures(window) + " | " + workText(window) + " | " + processorText(window) + " | " +
            stepsText(window) + " | " + memoryText(m_memory) + " | " + m_spikes.window().text();
    if (m_lost)
      text += format(" | %llu events of this log lost", (unsigned long long)m_lost);
    if (!m_inactive.empty())
      text += " | asked for, not in effect: " + m_inactive;
    return text;
  }

  std::string Collector::frameText(const Window &window, int64_t now) const {
    const auto frames = distribution(window.intervals), busy = distribution(window.busy);
    const auto limit = limitOf(window);
    std::string text = format("[PerfFrame] frames=%zu ids=%llu-%llu | frameMs ", frames.count,
                              (unsigned long long)window.firstFrame, (unsigned long long)window.lastFrame);
    text += fields(frames) + format(" fps=%.2f | gpuBusyEstMs ", double(window.pictures[Picture::Rendered]) /
                                                                     std::max(seconds(window.began, now), 1e-9));
    text += fields(busy) + " | gpuIdle=" + (limit.busy >= 0 ? format("%.2f%%", 100 * (1 - limit.busy)) : "n/a") +
            " gpuIdleMs " + fields(distribution(window.idle)) +
            " verdict=" + (limit.name.empty() ? "n/a" : limit.name) +
            format(" | cpuNeedMs=%.2f | slowFrames=%zu lostMs=%.1f spikes=%llu logged=%llu", limit.processor,
                   frames.slow, frames.lost, (unsigned long long)(m_spikes.all().spikes - m_detailSpikes),
                   (unsigned long long)(m_spikes.all().logged - m_detailLogged));
    return text + " | " + otherPictures(window) + " | " + workText(window) + " | " + processorText(window) +
           " | frameMs: wall time between presented pictures; gpuBusyEstMs: wall time from a frame's first command to "
           "its last, not how full the card was";
  }

  std::vector<Line> Collector::advance(int64_t now, bool detailed, uint64_t lost) {
    m_lost = lost;
    if (!m_began) {
      m_began = m_window.began = m_detail.began = now;
      m_window.steps = m_memorySteps = StepSums::current();
      m_detail.calledBefore = CallSums::current();
    }
    m_spikes.advance(now, detailed, m_lines);
    for (auto &picture : m_spikes.takeLaidOut())
      m_window.laid.push_back(std::move(picture));
    checkMemory(now);
    if (now - m_window.began >= perfInterval) {
      // One line says that the pictures stopped, the ones after it nothing.
      if (m_window.calls || m_window.pictures[Picture::Rendered]) {
        m_lines.push_back({"[Perf] " + perfText(m_window, now)});
        addCauseLines(m_window);
      } else if (!m_silent)
        m_lines.push_back({format("[Perf] no picture for %.0f s", seconds(m_window.began, now))});
      m_silent = !m_window.calls;
      m_window = {.began = now, .steps = StepSums::current(), .sample = m_sample, .sampled = m_sampled};
      m_spikes.restartWindow();
    }
    if (!detailed)
      restartDetail(now);
    else if (m_detail.intervals.size() >= detailedFrames) {
      m_lines.push_back({frameText(m_detail, now)});
      addPassLines(m_detail);
      m_lines.push_back({sceneText(m_detail)});
      m_lines.push_back({callsText(m_detail)});
      restartDetail(now);
    }
    return std::exchange(m_lines, {});
  }

  void Collector::addSample(const ProcessorSample &sample) {
    m_sample = sample;
    if (!std::exchange(m_window.sampled, true))
      m_window.sample = sample;
    m_sampled = true;
    m_spikes.addSample(sample);
  }

  // Beside [Perf]: what the time went to.
  void Collector::addCauseLines(Window &window) {
    m_lines.push_back({partsText(m_spikes.table(), window.parts, window.calls) + " | " + ranText(window)});
    m_lines.push_back({slowText(m_spikes.table(), window.laid)});
    const auto &passes = window.passes;
    if (!passes.frames.empty()) {
      const auto frame = distribution(passes.frames);
      m_lines.push_back(
          {format("[PerfPasses] the card's ms by pass, median/95%% over %zu timed frames of %llu, the ten "
                  "with the largest mean: ",
                  passes.frames.size(), (unsigned long long)window.calls) +
           passes.largest(10) + format(" | the whole frame %.2f/%.2f | medians do not add up", frame.p50, frame.p95) +
           (passes.truncated ? format(" | %u passes NOT TIMED for want of queries", passes.truncated) : "")});
    } else if (!m_saidUntimed)
      m_lines.push_back({"[PerfPasses] n/a: no frame carried pass timers (rtx.native.gpuPassTimers = 1 times every "
                         "frame); said once"});
    m_saidUntimed = passes.frames.empty();
  }

  // How much of the time they had work the two threads really ran.
  std::string Collector::ranText(const Window &window) const {
    const auto &a = window.sample, &b = m_sample;
    if (!window.sampled || !window.calls || b.at <= a.at)
      return "processor time n/a";
    const double n = double(window.calls);
    const auto &h = window.host;
    const auto &r = h.waited;
    const double waits = r.fence + r.acquire + r.queueLock + r.queuePresent;
    const double due[] = {h.interval - h.mutex - h.wait - h.sleep - (h.renderThread ? 0 : waits),
                          h.renderThread ? r.render - waits : 0};
    static constexpr const char *names[] = {"the game's thread", "the render thread"};
    std::string text = "processor ms a frame: ";
    double both = 0;
    bool known = true;
    for (int i = 0; i < MainThreadCount; ++i) {
      if (!b.ids[i])
        continue;
      if (a.ids[i] != b.ids[i] || a.threads[i] < 0 || b.threads[i] < 0) {
        text += std::string(names[i]) + " n/a, ";
        known = false;
        continue;
      }
      const double ran = b.threads[i] - a.threads[i];
      both += ran;
      text += format("%s ran %.2f of the %.2f it had work (not running %.2f), ", names[i], ran / n,
                     std::max(0.0, due[i]) / n, std::max(0.0, due[i] - ran) / n);
    }
    text += known && a.process >= 0 && b.process >= 0
                ? format("all other threads together %.2f", std::max(0.0, b.process - a.process - both) / n)
                : "all other threads n/a";
    return text + (a.faults >= 0 && b.faults >= 0 ? format(", page faults %.1f", double(b.faults - a.faults) / n)
                                                  : ", page faults n/a");
  }

  // Of the frames whose statistics were read: a few in a second.
  std::string Collector::sceneText(const Window &window) const {
    const auto &w = m_work;
    const auto share = [](const Range &range, double unit, int digits) {
      return range.count ? format("%.*f (%.*f to %.*f)", digits, unit * range.mean(), digits, unit * range.lowest,
                                  digits, unit * range.highest)
                         : std::string("n/a");
    };
    const bool traced = window.lit.count != 0;
    std::string text = format("[SceneStats] frames=%llu | tlasInstances=", (unsigned long long)window.calls);
    text +=
        traced ? share(window.instances, 1, 0) : "n/a, " + format("%llu %s", (unsigned long long)w.instances, w.unit);
    text += format(" | lights=%u active=", w.lights) + share(window.activeLights, 1, 0);
    text += " | bounces=" + (traced ? std::to_string(w.bounces) : "n/a") + " sparseRate=" + share(window.lit, 1, 3) +
            " cacheHit=" + share(window.cacheHits, 100, 2) +
            " cacheEntries=" + (window.cacheHits.count ? std::to_string(w.cacheEntries) : "n/a");
    text += format(" | render=%ux%u output=%ux%u upscaler=\"%s%s%s\" vsync=%d", w.renderWidth, w.renderHeight,
                   w.outputWidth, w.outputHeight, w.upscaler, w.mode[0] ? " " : "", w.mode, int(w.vsync));
    text += m_memory.allowed ? format(" | vramMiB driverUsed=%.0f budget=%.0f", double(m_memory.used) / 1048576,
                                      double(m_memory.allowed) / 1048576)
                             : " | vramMiB n/a";
    if (window.workChanges)
      text += format(" | CHANGED %u times in this stretch (the last is shown)", window.workChanges);
    return text + " | mean (lowest to highest); sparseRate: share of the pixels lit; cacheHit: % of the light cache's "
                  "queries it answered";
  }

  // The host's calls: wall time on its threads, summed, with the wait for the
  // lock they share. A call made from within another is in both.
  std::string Collector::callsText(const Window &window) const {
    struct Row {
      std::string name;
      double calls, microseconds, longest;
    };
    std::vector<Row> rows;
    const double n = double(std::max<uint64_t>(1, window.calls));
    const auto now = CallSums::current();
    double total = 0;
    for (uint32_t i = 0; i < callCount; ++i) {
      const uint64_t calls = now.calls[i][0] - window.calledBefore.calls[i][0];
      const double longest = double(callTotals[i].longest.exchange(0, std::memory_order_relaxed)) / 1e3;
      if (!calls)
        continue;
      std::string_view name = callTotals[i].name.load(std::memory_order_relaxed);
      if (name.starts_with("remixapi_"))
        name.remove_prefix(9);
      rows.push_back({shortName(name), double(calls) / n,
                      double(now.calls[i][1] - window.calledBefore.calls[i][1]) / 1e3 / n, longest});
      total += rows.back().microseconds;
    }
    std::stable_sort(rows.begin(), rows.end(), [](auto &a, auto &b) { return a.microseconds > b.microseconds; });
    std::string text =
        format("[PerfApi] frames=%llu (name=calls/frame,us/frame,maxUs)", (unsigned long long)window.calls);
    for (const auto &row : rows)
      text += format(" %s=%.2f,%.2f,%.2f", row.name.c_str(), row.calls, row.microseconds, row.longest);
    return text + format(" | totalUsPerFrame=%.2f | wall time on the host's threads, summed, waits for the lock "
                         "included; Present is not in it",
                         total);
  }

  void Collector::checkMemory(int64_t now) {
    if (!m_memory.allowed)
      return;
    const auto restart = [&] {
      m_memoryBase = m_memory.used;
      m_memoryBaseAt = now;
      m_memorySteps = StepSums::current();
    };
    if (!m_memoryBaseAt || m_memory.used < m_memoryBase)
      return restart();
    if (m_memory.used < m_memoryBase + memoryGrowth || now - m_memoryBaseAt < memoryInterval)
      return;
    const auto &a = m_memorySteps.causes[size_t(Cause::Allocate)];
    const auto steps = StepSums::current();
    const auto &b = steps.causes[size_t(Cause::Allocate)];
    m_lines.push_back({format("[VramGrowth] driver usage %.0f MiB / budget %.0f MiB | +%.0f MiB in %.0f s | in that "
                              "time %llu allocations for meshes, textures, host passes and the path tracer, %.0f MiB "
                              "(freed: n/a; denoiser, upscaler, effects, particles, the driver itself and a graphics "
                              "device of the host's own: n/a)",
                              double(m_memory.used) / 1048576, double(m_memory.allowed) / 1048576,
                              double(m_memory.used - m_memoryBase) / 1048576, seconds(m_memoryBaseAt, now),
                              (unsigned long long)(b.count - a.count), double(b.bytes - a.bytes) / 1048576)});
    restart();
  }

  void Collector::addPassLines(const Window &window) {
    const auto &passes = window.passes;
    if (passes.frames.empty()) {
      m_lines.push_back({"[PerfGpu] n/a: no frame with pass timers has finished (or this queue has no timestamps)"});
      return;
    }
    const auto frame = distribution(passes.frames), sum = distribution(passes.sums);
    // What the timestamps cost: the same stretch, frames with against frames without.
    const auto timed = distribution(window.timed), untimed = distribution(window.untimed);
    const std::string cost =
        timed.count < 20 || untimed.count < 20
            ? "n/a (every frame is timed, or too few are)"
            : format("%+.3f ms a frame (median card time of %zu frames with them against %zu without)",
                     timed.p50 - untimed.p50, timed.count, untimed.count);
    m_lines.push_back(
        {format("[PerfGpu] samples=%zu (stage=p50/p95/max ms, sorted by avg) ", passes.frames.size()) +
         passes.passes() +
         format(" | the card's time in one queue, from the end of the work before a pass to its own end, without the "
                "passes inside it | passes together p50 %.3f, whole frame p50 %.3f avg %.3f max %.3f; the time no pass "
                "covers is in NoPass and in the rows of passes that hold others (PathTracerBetweenPasses), see "
                "[PerfGpuGaps]",
                sum.p50, frame.p50, frame.average, frame.maximum) +
         " | the pass timers' own cost: " + cost +
         (passes.truncated ? format(" | %u passes NOT TIMED for want of queries", passes.truncated) : "") + " | " +
         workText(window)});
    m_lines.push_back({format("[PerfGpuGaps] samples=%zu (pass before>pass after=p50/p95/max ms, sorted by avg) ",
                              passes.frames.size()) +
                       passes.gaps(24)});
  }

  void Collector::restartDetail(int64_t now) {
    m_detail = {.began = now, .calledBefore = CallSums::current()};
    m_detailSpikes = m_spikes.all().spikes;
    m_detailLogged = m_spikes.all().logged;
  }

  std::string Collector::soFar(int64_t now) const {
    return "[PerfNow] since the last [Perf] line, as of now: " + perfText(m_window, now);
  }

  std::string Collector::summary(int64_t now) const {
    const auto d = m_all.distribution();
    const double wall = seconds(m_began, now);
    std::string text =
        format("[PerfSummary] %.0f s, %llu %s frames, %.1f fps, frame ms p50/p95/p99 ", wall,
               (unsigned long long)m_rendered, m_work.renderer, double(m_rendered) / std::max(wall, 1e-9));
    text += d.count ? format("%.1f/%.1f/%.1f (within 1%%), max %.1f; %zu slow frames (over 1.5 x p50) lost %.0f ms",
                             d.p50, d.p95, d.p99, d.maximum, d.slow, d.lost)
                    : "n/a";
    return text + " | at the end: " + workText(m_window) + " | highest " + memoryText(m_memoryPeak) + " | " +
           m_spikes.all().text() + format(" | %llu events of this log lost", (unsigned long long)m_lost);
  }
} // namespace remix::perf
