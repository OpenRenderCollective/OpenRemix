#include "platform/perf_collector.h"
#include <cmath>
#include <string_view>
#include <tuple>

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

    constexpr double mebibyte = 1048576;
    // Where the frame time went on the processor: sums over the calls.
    struct Processor {
      double own = 0, calls = 0;  // the host's thread: its own work, and OpenRemix's within it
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
        own = std::max(0.0, f.interval - f.total - f.api);
        calls = std::max(0.0, call) + f.api;
        render = f.renderThread ? std::max(0.0, r.render - waits) : 0;
      }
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

  void PassTimes::put(Table &table, const std::map<std::pair<std::string, std::string>, double> &frame) {
    for (const auto &[name, milliseconds] : frame) {
      auto &values = table[name];
      values.resize(frames.size()); // the frames before that did not have it
      values.back() = float(milliseconds);
    }
  }
  void PassTimes::add(const gpu::FrameTimings &frame) {
    frames.push_back(float(frame.frameMilliseconds));
    truncated += frame.truncated;
    std::map<std::pair<std::string, std::string>, double> passes, gaps;
    for (const auto &pass : frame.passes)
      passes[{pass.name, {}}] += pass.selfMilliseconds;
    passes[{"between the passes", {}}] = frame.untimedMilliseconds;
    double sum = 0;
    for (const auto &gap : frame.gaps) {
      // Together the gaps are all the time that no innermost pass covers.
      sum -= gap.milliseconds;
      const auto side = [&](uint32_t pass, const char *edge) {
        return pass != gpu::noPass ? std::string(frame.passes[pass].name)
                                   : std::string(edge) + " of " +
                                         (gap.parent == gpu::noPass ? "the frame" : frame.passes[gap.parent].name);
      };
      gaps[{side(gap.after, "start"), side(gap.before, "end")}] += gap.milliseconds;
    }
    sums.push_back(float(std::max(0.0, sum + frame.frameMilliseconds)));
    put(m_passes, passes);
    put(m_gaps, gaps);
  }
  std::vector<std::pair<PassTimes::Table::const_iterator, Distribution>> PassTimes::sorted(const Table &table) const {
    std::vector<std::pair<Table::const_iterator, Distribution>> sorted;
    for (auto row = table.begin(); row != table.end(); ++row) {
      auto all = row->second;
      all.resize(frames.size());
      sorted.emplace_back(row, distribution(std::move(all)));
    }
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](auto &a, auto &b) { return a.second.average > b.second.average; });
    return sorted;
  }
  void PassTimes::rows(std::vector<std::string> &lines, double least) const {
    const auto times = [](Row row, const Distribution &d) {
      return row.number("ms", d.average, 3)
          .number("p50Ms", d.p50, 3)
          .number("p95Ms", d.p95, 3)
          .number("maxMs", d.maximum, 3);
    };
    for (const auto &[row, d] : sorted(m_passes))
      lines.push_back(times(Row("Pass").text("name", row->first.first), d));
    double rest = 0;
    size_t smaller = 0;
    for (const auto &[row, d] : sorted(m_gaps))
      if (d.average >= least)
        lines.push_back(times(Row("Gap").text("after", row->first.first).text("before", row->first.second), d));
      else
        rest += d.average, ++smaller;
    if (smaller)
      lines.push_back(Row("Gap").count("smallerOnes", smaller).number("ms", rest, 3));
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
    // The slowest ones from above, the last bin in part.
    const auto slowest = [&](uint64_t wanted) {
      double sum = 0;
      uint64_t left = wanted = std::max<uint64_t>(1, wanted);
      for (size_t i = m_bins.size(); left && i--;) {
        const auto some = std::min<uint64_t>(left, m_bins[i]);
        sum += double(some) * value(i);
        left -= some;
      }
      return sum / double(wanted);
    };
    out.slowest1 = slowest(m_count / 100), out.slowest5 = slowest(m_count / 20);
    return out;
  }

  Times timesOf(const Window &window, const ProcessorSample *now) {
    Times out;
    if (!window.calls)
      return out;
    const double n = double(window.calls);
    const auto &h = window.host;
    const auto &r = h.waited;
    const Processor p(h);
    out.frame = h.interval / n;
    out.renderThread = h.renderThread;
    const double waits = r.fence + r.acquire + r.queueLock + r.queuePresent;
    out.host.waits = std::min(h.interval, h.mutex + h.wait + h.sleep + (h.renderThread ? 0 : waits)) / n;
    out.host.work = out.frame - out.host.waits;
    if (h.renderThread) {
      out.render.work = p.render / n;
      out.render.waits = waits / n;
      out.render.idle = std::max(0.0, out.frame - out.render.work - out.render.waits);
    }
    if (window.sampled && now && now->at > window.sample.at) {
      const auto &a = window.sample, &b = *now;
      double both = 0;
      bool known = a.process >= 0 && b.process >= 0;
      ThreadTimes *threads[MainThreadCount] = {&out.host, &out.render};
      for (int i = 0; i < MainThreadCount; ++i) {
        if (!b.ids[i])
          continue;
        if (a.ids[i] != b.ids[i] || a.threads[i] < 0 || b.threads[i] < 0) {
          known = false;
          continue;
        }
        threads[i]->ran = (b.threads[i] - a.threads[i]) / n;
        both += threads[i]->ran;
      }
      out.othersRan = knownIf(known, std::max(0.0, (b.process - a.process) / n - both));
      out.faults = knownIf(a.faults >= 0 && b.faults >= 0, double(b.faults - a.faults) / n);
    }
    const auto busy = distribution(window.busy), idle = distribution(window.idle);
    if (busy.count && idle.count) {
      out.busy = busy.average / std::max(busy.average + idle.average, 1e-9);
      out.idle = idle.average;
    }
    auto &f = out.facts;
    f.card = std::isnan(out.busy) ? -1 : out.busy;
    f.host = p.own / n, f.calls = p.calls / n, f.render = p.render / n;
    f.hostRan = std::isnan(out.host.ran) ? -1 : out.host.ran;
    f.screen = p.screen / n, f.sleep = p.sleep / n, f.cardWait = p.card / n;
    return out;
  }

  void Collector::take(Event &&event) {
    if (const auto *picture = std::get_if<Picture>(&event))
      addPicture(*picture);
    else if (const auto *frame = std::get_if<Frame>(&event))
      addFrame(*frame);
    else if (const auto *step = std::get_if<Step>(&event))
      m_spikes.addStep(*step);
    else if (const auto *settings = std::get_if<Settings>(&event))
      addSettings(*settings);
    else if (const auto *passes = std::get_if<Passes>(&event)) {
      if (passes->timings) {
        m_window.passes.add(*passes->timings);
        m_spikes.addPasses(*passes->timings);
      }
    } else if (auto *note = std::get_if<Note>(&event)) {
      switch (note->kind) {
      case Note::Head:
        m_head.push_back(note->text);
        [[fallthrough]];
      case Note::Line:
        m_lines.push_back(std::move(note->text));
        break;
      case Note::NotInEffect:
        m_inactive = note->text.empty() ? "nothing" : std::move(note->text);
        m_lines.push_back(Row("NotInEffect").text("settings", m_inactive));
        break;
      case Note::Section:
        m_ending = true;
        m_nextSection = note->text;
        m_waiting.push_back(Row("Mark").text("text", note->text).text("section", "begins"));
        break;
      case Note::Mark:
        (m_ending ? m_waiting : m_lines).push_back(Row("Mark").text("text", note->text));
        break;
      }
    }
  }

  // A row for each setting that changed. The first time: for each that is not at its default.
  void Collector::addSettings(const Settings &settings) {
    auto &lines = m_settingsKnown ? m_waiting : m_lines;
    m_ending = m_ending || m_settingsKnown;
    for (const auto &[name, value] : settings.values) {
      const auto before = m_settings.find(name);
      if (before != m_settings.end() && before->second == value)
        continue;
      Row row("Setting");
      row.text("name", name).text("value", value);
      if (m_settingsKnown)
        row.text("was", before == m_settings.end() ? "its default" : before->second);
      lines.push_back(row);
    }
    for (const auto &[name, value] : m_settings)
      if (!settings.values.contains(name))
        lines.push_back(Row("Setting").text("name", name).text("value", "its default").text("was", value));
    m_settings = settings.values;
    m_settingsKnown = true;
  }

  void Collector::addPicture(const Picture &picture) {
    ++m_window.pictures[picture.kind];
    ++m_pictures[picture.kind];
    if (picture.kind == Picture::Repeated)
      m_spikes.addRepeated();
    if (picture.kind != Picture::Rendered)
      return;
    const int64_t before = std::exchange(m_lastRendered, picture.at);
    if (!before)
      return;
    const double interval = double(picture.at - before) / 1e6;
    m_all.add(interval);
    m_spikes.addPicture(picture, interval);
    m_window.intervals.push_back(float(interval));
  }

  void Collector::addFrame(const Frame &frame) {
    const auto shown = [](const Work &w) {
      return std::tuple(std::string_view(w.renderer), std::string_view(w.upscaler), std::string_view(w.mode),
                        w.renderWidth, w.renderHeight, w.outputWidth, w.outputHeight, w.vsync, w.lowLatency,
                        w.generated);
    };
    const bool changed = shown(frame.work) != shown(m_work);
    m_work = frame.work;
    if (changed)
      m_lines.push_back(pictureRow());
    m_memory = frame.memory;
    m_spikes.addFrame(frame.host);
    auto &w = m_window;
    w.parts.add(m_spikes.newest());
    if (m_memory.used > m_memoryPeak.used)
      m_memoryPeak = m_memory;
    const auto &card = frame.host.waited.card;
    if (!w.calls++)
      w.firstFrame = frame.host.waited.frame;
    w.lastFrame = frame.host.waited.frame;
    add(w.host, frame.host);
    if (card.measured) {
      w.busy.push_back(float(card.busy));
      (card.passesTimed ? w.timed : w.untimed).push_back(float(card.busy));
    }
    if (card.idleMeasured)
      w.idle.push_back(float(card.idle));
    if (frame.work.lit >= 0)
      w.lit.add(frame.work.lit);
    if (frame.work.cacheHits >= 0)
      w.cacheHits.add(frame.work.cacheHits);
    w.instances.add(double(frame.work.instances));
    w.activeLights.add(frame.work.activeLights);
  }

  void Collector::addSample(const ProcessorSample &sample) {
    m_sample = sample;
    if (!std::exchange(m_window.sampled, true))
      m_window.sample = sample;
    m_sampled = true;
    m_processPeak = std::max(m_processPeak, sample.memory);
    m_spikes.addSample(sample);
  }

  namespace {
    std::string size(uint32_t width, uint32_t height) { return std::to_string(width) + "x" + std::to_string(height); }
    double inMebibytes(int64_t bytes) { return bytes < 0 ? notKnown : double(bytes) / mebibyte; }
    double inMebibytes(const CardMemory &memory, uint64_t bytes) {
      return knownIf(memory.allowed != 0, double(bytes) / mebibyte);
    }
  } // namespace

  Row Collector::pictureRow() const {
    const auto &w = m_work;
    return Row("Picture")
        .text("renderer", w.renderer)
        .text("rendered", size(w.renderWidth, w.renderHeight))
        .text("shown", size(w.outputWidth, w.outputHeight))
        .text("upscaler", w.upscaler)
        .text("quality", w.mode[0] ? w.mode : "none")
        .count("generatedPerFrame", w.generated)
        .yes("vsync", w.vsync)
        .yes("lowLatency", w.lowLatency);
  }

  // The same figures for a report, for the running one and for the whole run.
  void Collector::framesIn(Row &row, const Distribution &d, double seconds, const uint64_t *pictures,
                           const Spikes::Counts &counts) const {
    const auto ms = [&](const char *key, double value) { row.number(key, knownIf(d.count != 0, value)); };
    const double wall = std::max(seconds, 1e-9);
    row.count("rendered", pictures[Picture::Rendered])
        .number("fps", double(pictures[Picture::Rendered]) / wall)
        .number("shownFps", double(pictures[Picture::Rendered] + pictures[Picture::Generated]) / wall);
    ms("ms", d.average), ms("p50Ms", d.p50), ms("p95Ms", d.p95), ms("p99Ms", d.p99), ms("maxMs", d.maximum);
    ms("slowest5PercentMs", d.slowest5), ms("slowest1PercentMs", d.slowest1);
    row.count("slow", counts.slow)
        .number("slowLostMs", counts.lost, 1)
        .count("generated", pictures[Picture::Generated])
        .count("shownTwice", pictures[Picture::Copied])
        .count("repeatedWhilePreparing", pictures[Picture::Repeated]);
  }

  void Collector::report(int64_t now, Level level) {
    const auto &w = m_window;
    const auto times = timesOf(w, m_sampled ? &m_sample : nullptr);
    const double wall = seconds(w.began, now), least = .02 * times.frame;
    Row head("Report");
    head.count("number", ++m_reports).text("level", levelNames[size_t(level)]).number("seconds", wall);
    head.text("frames", std::to_string(w.firstFrame) + "-" + std::to_string(w.lastFrame));
    if (!m_section.empty())
      head.text("section", m_section);
    if (m_lost != m_lostSaid)
      head.count("eventsLost", m_lost - std::exchange(m_lostSaid, m_lost));
    m_lines.push_back(head);
    Row frames("Frames");
    framesIn(frames, distribution(w.intervals), wall, w.pictures.data(), m_spikes.window());
    m_lines.push_back(frames);
    auto facts = times.facts;
    facts.vsync = m_work.vsync;
    const char *limit = limitOf(facts);
    m_lines.push_back(Row("Limit")
                          .text("by", limit ? limit : "n/a")
                          .number("cardHadWorkPercent", 100 * times.busy, 1)
                          .number("cardIdleMs", times.idle)
                          .number("busierThreadMs", times.processor())
                          .number("frameMs", times.frame));
    const auto card = [&](const char *what, const std::vector<float> &values) {
      const auto d = distribution(values);
      const bool any = d.count != 0;
      m_lines.push_back(Row("Card")
                            .text("time", what)
                            .count("frames", d.count)
                            .number("ms", knownIf(any, d.average))
                            .number("p50Ms", knownIf(any, d.p50))
                            .number("p95Ms", knownIf(any, d.p95))
                            .number("p99Ms", knownIf(any, d.p99))
                            .number("maxMs", knownIf(any, d.maximum)));
    };
    card("had work", w.busy);
    card("idle", w.idle);
    threadRows(times, least);
    besideRows(w);
    m_spikes.window().rows(m_lines, "Cause");
    if (const auto &counts = m_spikes.window(); counts.slow != counts.explained)
      m_lines.push_back(Row("Cause")
                            .text("cause", "not looked into yet, or from the report before")
                            .number("frames", double(counts.slow) - double(counts.explained), 0));
    groupRows(m_lines, m_spikes.table(), w.laid);
    if (level >= Level::Passes) {
      passRows(times);
      callRows(w);
    }
    m_lines.push_back(pictureRow());
    sceneRow(w);
    m_lines.push_back(Row("Memory")
                          .number("cardUsedMiB", inMebibytes(m_memory, m_memory.used), 0)
                          .number("cardAllowedMiB", inMebibytes(m_memory, m_memory.allowed), 0)
                          .number("cardHighestMiB", inMebibytes(m_memoryPeak, m_memoryPeak.used), 0)
                          .number("processMiB", inMebibytes(m_sample.memory), 0));
    if (!m_inactive.empty() && m_inactive != "nothing")
      m_lines.push_back(Row("NotInEffect").text("settings", m_inactive));
    // Every frame time, for whoever wants to count in another way.
    constexpr size_t inRow = 100;
    for (size_t i = 0; i < w.intervals.size(); i += inRow) {
      std::string values;
      for (size_t j = i; j < std::min(i + inRow, w.intervals.size()); ++j) {
        char value[32];
        std::snprintf(value, sizeof(value), "%s%.2f", j > i ? " " : "", double(w.intervals[j]));
        values += value;
      }
      m_lines.push_back(Row("Times").count("first", i).text("ms", values));
    }
  }

  void Collector::restart(int64_t now) {
    m_window = {.began = now,
                .steps = StepSums::current(),
                .calledBefore = CallSums::current(),
                .sample = m_sample,
                .sampled = m_sampled};
    m_spikes.restartWindow();
  }

  std::vector<std::string> Collector::advance(int64_t now, Level level, uint64_t lost) {
    m_lost = lost;
    if (!m_began) {
      m_began = now;
      m_memorySteps = StepSums::current();
      restart(now);
    }
    m_spikes.advance(now, level >= Level::Detail ? UINT64_MAX : slowRows, m_lines);
    for (auto &picture : m_spikes.takeLaidOut())
      m_window.laid.push_back(std::move(picture));
    checkMemory(now);
    const int64_t length = now - m_window.began;
    const bool any = m_window.calls || m_window.pictures[Picture::Rendered];
    if (m_ending || length >= (level >= Level::Passes ? reportIntervalPasses : reportInterval)) {
      if (any)
        report(now, level);
      else if (!m_ending && !std::exchange(m_silent, true)) // the ones after it say nothing
        m_lines.push_back(Row("NoPicture").number("seconds", seconds(m_window.began, now)));
      m_silent = m_silent && !any;
      if (m_ending) {
        for (auto &line : m_waiting)
          m_lines.push_back(std::move(line));
        m_waiting.clear();
        if (!m_nextSection.empty())
          m_section = std::exchange(m_nextSection, {});
        m_ending = false;
      }
      restart(now);
    }
    return std::exchange(m_lines, {});
  }

  // The whole first: the frame, then what each of the two threads did in it.
  // They work beside each other, so each has the frame time for itself.
  void Collector::threadRows(const Times &times, double least) {
    if (!m_window.calls)
      return;
    const double n = double(m_window.calls);
    FrameParts mean;
    mean.add(m_window.parts, 1 / n);
    const auto thread = [&](const char *name, const ThreadTimes &t, size_t first, size_t end) {
      m_lines.push_back(Row("Thread")
                            .text("thread", name)
                            .number("frameMs", times.frame)
                            .number("workMs", t.work)
                            .number("knownWaitsMs", t.waits)
                            .number("idleMs", t.idle)
                            .number("ranMs", t.ran)
                            .number("notRunningMs", t.ran > t.work ? 0 : t.work - t.ran));
      std::vector<uint32_t> ids;
      for (size_t i = first; i < end; ++i)
        ids.push_back(uint32_t(i));
      m_spikes.table().rows(m_lines, [&] { return Row("Part").text("thread", name); }, mean, nullptr, ids, least);
    };
    if (times.renderThread) {
      thread("host", times.host, 0, size_t(Part::Scene));
      thread("render", times.render, size_t(Part::Scene), partCount);
    } else
      thread("host", times.host, 0, partCount);
    m_lines.push_back(Row("Thread")
                          .text("thread", "all others")
                          .number("ranMs", times.othersRan)
                          .number("pageFaults", times.faults, 1));
    if (mean.dropped)
      m_lines.push_back(Row("PartsNotRecorded").count("number", m_window.parts.dropped));
    const auto &names = m_spikes.table().counts();
    for (size_t i = 0; i < names.size(); ++i)
      if (const double value = mean.countAt(i); value > 0)
        m_lines.push_back(Row("Count").text("name", names[i]).number("perFrame", value, value < 10 ? 3 : 1));
  }

  void Collector::passRows(const Times &times) {
    const auto &passes = m_window.passes;
    if (passes.frames.empty()) {
      m_lines.push_back(Row("Passes").count("timedFrames", 0).number("ms", notKnown));
      return;
    }
    const auto frame = distribution(passes.frames), sum = distribution(passes.sums);
    // What the timestamps cost: the same stretch, frames with against frames without.
    const auto timed = distribution(m_window.timed), untimed = distribution(m_window.untimed);
    Row row("Passes");
    row.count("timedFrames", frame.count)
        .number("ms", frame.average, 3)
        .number("p50Ms", frame.p50, 3)
        .number("p95Ms", frame.p95, 3)
        .number("maxMs", frame.maximum, 3)
        .number("inPassesMs", sum.average, 3)
        .number("timersCostMs", knownIf(timed.count >= 20 && untimed.count >= 20, timed.p50 - untimed.p50), 3);
    if (passes.truncated)
      row.count("passesNotTimed", passes.truncated);
    m_lines.push_back(row);
    passes.rows(m_lines, .005 * times.frame);
  }

  void Collector::sceneRow(const Window &window) {
    const auto &w = m_work;
    const bool traced = window.lit.count != 0;
    Row row("Scene");
    const auto range = [&](const std::string &name, const Range &r, double unit, int digits) {
      const bool any = r.count != 0;
      row.number(name, knownIf(any, unit * r.mean()), digits)
          .number(name + "Lowest", knownIf(any, unit * r.lowest), digits)
          .number(name + "Highest", knownIf(any, unit * r.highest), digits);
    };
    range(w.unit, window.instances, 1, 0);
    row.number("lights", knownIf(traced, w.lights), 0);
    range("activeLights", traced ? window.activeLights : Range{}, 1, 0);
    row.number("bounces", knownIf(traced, w.bounces), 0);
    range("litPixelsPercent", window.lit, 100, 1);
    range("lightCacheHitPercent", window.cacheHits, 100, 1);
    row.number("lightCacheEntries", knownIf(window.cacheHits.count != 0, w.cacheEntries), 0);
    m_lines.push_back(row);
  }

  // The host's calls: wall time on its threads, summed, with the wait for the
  // lock they share. A call made from within another is in both.
  void Collector::callRows(const Window &window) {
    struct Called {
      std::string name;
      double calls, microseconds, longest;
    };
    std::vector<Called> rows;
    const double n = double(std::max<uint64_t>(1, window.calls));
    const auto now = CallSums::current();
    for (uint32_t i = 0; i < callCount; ++i) {
      const uint64_t calls = now.calls[i][0] - window.calledBefore.calls[i][0];
      const double longest = double(callTotals[i].longest.exchange(0, std::memory_order_relaxed)) / 1e3;
      if (!calls)
        continue;
      std::string_view name = callTotals[i].name.load(std::memory_order_relaxed);
      if (name.starts_with("remixapi_"))
        name.remove_prefix(9);
      rows.push_back({std::string(name), double(calls) / n,
                      double(now.calls[i][1] - window.calledBefore.calls[i][1]) / 1e3 / n, longest});
    }
    std::stable_sort(rows.begin(), rows.end(), [](auto &a, auto &b) { return a.microseconds > b.microseconds; });
    for (const auto &row : rows)
      m_lines.push_back(Row("Call")
                            .text("name", row.name)
                            .number("perFrame", row.calls)
                            .number("ms", row.microseconds / 1e3, 4)
                            .number("longestMs", row.longest / 1e3, 3));
  }

  // Work that can hold up a frame, on all threads, summed: not wall time.
  void Collector::besideRows(const Window &window) {
    static constexpr const char *names[causeCount] = {"shader compiles",
                                                      "memory allocations",
                                                      "memory freed",
                                                      "mod loads",
                                                      "",
                                                      "swapchains made",
                                                      "the host's work on other threads"};
    const auto current = StepSums::current();
    for (size_t i = 0; i < causeCount; ++i) {
      const auto &a = window.steps.causes[i], &b = current.causes[i];
      if (Cause(i) == Cause::Present || b.count == a.count)
        continue;
      Row row("Beside");
      row.text("kind", names[i])
          .count("times", b.count - a.count)
          .number("ms", double(b.nanoseconds - a.nanoseconds) / 1e6, 1);
      if (b.bytes > a.bytes)
        row.number("MiB", double(b.bytes - a.bytes) / mebibyte, 1);
      m_lines.push_back(row);
    }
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
    m_lines.push_back(Row("MemoryGrowth")
                          .number("cardUsedMiB", double(m_memory.used) / mebibyte, 0)
                          .number("cardAllowedMiB", double(m_memory.allowed) / mebibyte, 0)
                          .number("grewMiB", double(m_memory.used - m_memoryBase) / mebibyte, 0)
                          .number("inSeconds", seconds(m_memoryBaseAt, now), 1)
                          .count("ourAllocations", b.count - a.count)
                          .number("ourAllocationsMiB", double(b.bytes - a.bytes) / mebibyte, 0));
    restart();
  }

  std::vector<std::string> Collector::head(const char *date, Level level, uint32_t part) const {
    std::vector<std::string> lines;
    Row row("Log");
    row.count("format", 1).text("openremix", version()).text("date", date).text("level", levelNames[size_t(level)]);
    if (part > 1)
      row.count("part", part); // the one before is *.earlier.log
    lines.push_back(row);
    if (part > 1) {
      lines.insert(lines.end(), m_head.begin(), m_head.end());
      for (const auto &[name, value] : m_settings)
        lines.push_back(Row("Setting").text("name", name).text("value", value));
      if (!m_section.empty())
        lines.push_back(Row("Mark").text("text", m_section).text("section", "goes on"));
    }
    return lines;
  }

  std::string Collector::soFar(int64_t now) const {
    const auto times = timesOf(m_window, m_sampled ? &m_sample : nullptr);
    auto facts = times.facts;
    facts.vsync = m_work.vsync;
    const char *limit = limitOf(facts);
    const double wall = seconds(m_window.began, now);
    Row row("Now");
    row.number("seconds", wall, 1);
    framesIn(row, distribution(m_window.intervals), wall, m_window.pictures.data(), m_spikes.window());
    return row.text("limit", limit ? limit : "n/a")
        .number("cardHadWorkPercent", 100 * times.busy, 1)
        .number("hostWorkMs", times.host.work)
        .number("renderWorkMs", knownIf(times.renderThread, times.render.work))
        .number("cardUsedMiB", inMebibytes(m_memory, m_memory.used), 0)
        .number("processMiB", inMebibytes(m_sample.memory), 0);
  }

  std::vector<std::string> Collector::finish(int64_t now, Level level) {
    m_spikes.advance(now, level >= Level::Detail ? UINT64_MAX : slowRows, m_lines, true);
    for (auto &picture : m_spikes.takeLaidOut())
      m_window.laid.push_back(std::move(picture));
    if (m_window.calls || m_window.pictures[Picture::Rendered])
      report(now, level);
    for (auto &line : m_waiting)
      m_lines.push_back(std::move(line));
    m_waiting.clear();
    Row row("End");
    const double wall = seconds(m_began, now);
    row.number("seconds", wall, 1);
    framesIn(row, m_all.distribution(), wall, m_pictures.data(), m_spikes.all());
    row.number("cardHighestMiB", inMebibytes(m_memoryPeak, m_memoryPeak.used), 0)
        .number("processHighestMiB", inMebibytes(m_processPeak), 0)
        .count("eventsLost", m_lost);
    m_lines.push_back(row);
    m_spikes.all().rows(m_lines, "EndCause");
    return std::exchange(m_lines, {});
  }
} // namespace remix::perf
