#include "platform/perf_spikes.h"
#include <algorithm>
#include <utility>

namespace remix::perf {
  namespace {
    // A call into the driver or a wait for a lock: other threads can hold it up.
    bool driver(Part part) {
      switch (part) {
      case Part::Requests:
      case Part::Sleep:
      case Part::After:
      case Part::Host:
      case Part::Scene:
      case Part::Fence:
        return false;
      default:
        return true;
      }
    }
    const char *nameOf(Cause cause) {
      static constexpr const char *names[causeCount] = {"shader compile",     "memory allocation",
                                                        "memory being freed", "a mod being loaded",
                                                        "a present",          "the swapchain being made again",
                                                        "the host's own work"};
      return names[size_t(cause)];
    }
    double milliseconds(int64_t from, int64_t to) { return double(to - from) / 1e6; }
    int64_t nanoseconds(double milliseconds) { return int64_t(milliseconds * 1e6); }

  } // namespace

  void Spikes::Counts::rows(std::vector<std::string> &lines, const char *tag) const {
    std::vector<std::pair<std::string, Cause>> sorted(causes.begin(), causes.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](auto &a, auto &b) { return a.second.lost > b.second.lost; });
    for (const auto &[cause, sum] : sorted)
      lines.push_back(Row(tag).text("cause", cause).count("frames", sum.count).number("lostMs", sum.lost, 1));
  }

  double Spikes::median() const {
    auto sorted = m_recent;
    const size_t count = std::min(m_recentCount, sorted.size());
    if (!count)
      return 0;
    std::nth_element(sorted.begin(), sorted.begin() + count / 2, sorted.begin() + count);
    return sorted[count / 2];
  }

  void Spikes::addPicture(const Picture &picture, double interval) {
    const uint32_t repeated = std::exchange(m_repeated, 0);
    const double usual = median();
    // A start has nothing to be held against. One that waited for shaders, with
    // the last picture shown again meanwhile, is always slow.
    const bool slow = repeated || (m_recentCount >= 8 && isSlow(interval, usual));
    if (slow)
      for (auto *counts : {&m_window, &m_all}) {
        ++counts->slow;
        counts->lost += interval - usual;
      }
    m_pending.push_back(
        {picture.frame, picture.at - nanoseconds(interval), picture.at, interval, usual, slow, repeated});
    // One that waited for shaders is a start, not a frame like the others.
    if (!repeated)
      m_recent[m_recentCount++ % m_recent.size()] = float(interval);
  }

  void Spikes::addFrame(const HostFrame &frame) {
    m_frames.push_back({frame, m_table.read(frame)});
    m_usual.learn(m_frames.back().parts);
    m_renderedFrame = std::max(m_renderedFrame, frame.waited.frame);
    if (frame.waited.card.measured)
      m_cardFrame = std::max(m_cardFrame, frame.waited.card.frame);
    // As long as a slow frame may wait for what belongs to it, whatever the frame rate.
    while (m_frames.size() > 16 &&
           (m_frames.front().host.entered < frame.entered - 4'000'000'000 || m_frames.size() > 8192))
      m_frames.pop_front();
  }

  void Spikes::addPasses(const gpu::FrameTimings &timings) {
    TimedPasses frame{timings.frame, std::vector<float>(m_usualPasses.size())};
    const auto put = [&](std::string_view name, double milliseconds) {
      auto place = m_passes.find(name);
      if (place == m_passes.end()) {
        place = m_passes.emplace(std::string(name), m_passes.size()).first;
        m_usualPasses.push_back(0);
      }
      frame.milliseconds.resize(m_usualPasses.size());
      frame.milliseconds[place->second] += float(milliseconds);
    };
    for (const auto &pass : timings.passes)
      put(pass.name, pass.selfMilliseconds);
    put("between the passes", timings.untimedMilliseconds);
    ++m_learnedPasses;
    for (size_t i = 0; i < m_usualPasses.size(); ++i)
      m_usualPasses[i] = Usual::follow(m_usualPasses[i], frame.milliseconds[i], m_learnedPasses);
    m_timed.push_back(std::move(frame));
    if (m_timed.size() > 1024)
      m_timed.pop_front();
  }

  void Spikes::addSample(const ProcessorSample &sample) {
    m_samples.push_back(sample);
    if (m_samples.size() > 128)
      m_samples.pop_front();
  }

  void Spikes::addStep(const Step &step) {
    m_steps.push_back(step);
    if (m_steps.size() > 4096)
      m_steps.pop_front();
  }

  std::vector<Spikes::Piece> Spikes::layOut(const Shown &picture) const {
    std::vector<Piece> pieces;
    const auto clipped = [&](const Recorded &frame, uint32_t thread, int64_t low, int64_t high) {
      return [&pieces, &frame, thread, low, high](Part part, int64_t from, int64_t to, double ms) {
        const int64_t a = std::max(from, low), b = std::min(to, high);
        if (b <= a)
          return;
        // The same share of what it took.
        const double share = double(b - a) / double(to - from);
        pieces.push_back({part, a, b, thread, &frame, share, ms * share});
      };
    };
    const Recorded *own = nullptr;
    for (auto f = m_frames.rbegin(); f != m_frames.rend() && !own; ++f)
      if (f->host.waited.frame == picture.frame && f->host.waited.ended)
        own = &*f;
    // The host's thread, from the picture before to where this frame's rendering began.
    const int64_t rendering = own ? std::clamp(own->host.waited.began, picture.from, picture.to) : picture.to;
    for (const auto &f : m_frames)
      if (f.host.entered < rendering && f.host.entered + nanoseconds(f.host.interval) > picture.from)
        hostParts(f.host, clipped(f, f.host.thread, picture.from, rendering));
    if (own) {
      const auto &waited = own->host.waited;
      renderParts(waited, clipped(*own, waited.thread, rendering, picture.to));
      if (const int64_t from = std::max(waited.ended, picture.from); picture.to > from)
        pieces.push_back({Part::Presenter, from, picture.to, 0, nullptr, 1, milliseconds(from, picture.to)});
    }
    return pieces;
  }

  LaidOut Spikes::add(const Shown &picture, const std::vector<Piece> &pieces) const {
    LaidOut out;
    out.interval = picture.interval;
    auto &to = out.parts;
    to.milliseconds.resize(m_table.size());
    to.calls.resize(m_table.size());
    double explained = 0;
    for (const auto &piece : pieces) {
      to.milliseconds[size_t(piece.part)] += float(piece.milliseconds);
      explained += piece.milliseconds;
      if (!piece.frame)
        continue;
      const auto inside = [&](const auto &self, uint32_t id) -> void {
        for (const uint32_t part : m_table.children(id)) {
          if (piece.frame->parts.at(part) <= 0 && piece.frame->parts.callsAt(part) <= 0)
            continue;
          to.milliseconds[part] += float(piece.frame->parts.at(part) * piece.share);
          to.calls[part] += float(piece.frame->parts.callsAt(part) * piece.share);
          self(self, part);
        }
      };
      inside(inside, uint32_t(piece.part));
    }
    out.unknown = picture.interval - explained;
    // What there was to do is the frame's own, not a share.
    for (const auto &f : m_frames)
      if (f.host.waited.frame == picture.frame && f.host.waited.ended)
        to.counts = f.parts.counts;
    return out;
  }

  double Spikes::covered(const Piece &piece, Cause cause, bool sameThread) const {
    // The union: steps on several threads overlap each other.
    std::vector<std::pair<int64_t, int64_t>> spans;
    for (const auto &step : m_steps)
      if (step.cause == cause && (step.thread == piece.thread) == sameThread && step.ended > piece.from &&
          step.began < piece.to)
        spans.emplace_back(std::max(step.began, piece.from), std::min(step.ended, piece.to));
    std::sort(spans.begin(), spans.end());
    int64_t sum = 0, until = piece.from;
    for (const auto &[from, to] : spans) {
      sum += std::max<int64_t>(0, to - std::max(from, until));
      until = std::max(until, to);
    }
    return piece.to > piece.from ? double(sum) / double(piece.to - piece.from) : 0;
  }

  // The render thread while the host's was busy with a piece.
  void Spikes::meanwhileRows(const Shown &slow, const Piece &piece, std::vector<std::string> &lines) const {
    std::array<double, partCount> sums{};
    for (const auto &f : m_frames)
      if (f.host.renderThread && f.host.waited.ended)
        renderParts(f.host.waited, [&](Part part, int64_t from, int64_t to, double) {
          const double shared = milliseconds(std::max(from, piece.from), std::min(to, piece.to));
          if (shared > 0)
            sums[size_t(part)] += shared;
        });
    const double least = .02 * slow.median, whole = milliseconds(piece.from, piece.to);
    double rest = whole;
    const auto put = [&](const char *path, double ms) {
      lines.push_back(
          Row("SlowMeanwhile").count("frame", slow.frame).text("thread", "render").text("path", path).number("ms", ms));
    };
    for (size_t i = 0; i < partCount; ++i)
      if (sums[i] > least) {
        put(partNames[i], sums[i]);
        rest -= sums[i];
      }
    put("nothing to do, or smaller parts", std::max(0.0, rest));
  }

  void Spikes::processorRows(const Shown &slow, std::vector<std::string> &lines) const {
    // Between the last sample before the picture and the first one after it.
    const ProcessorSample *a = nullptr, *b = nullptr;
    for (const auto &sample : m_samples) {
      if (sample.at <= slow.from)
        a = &sample;
      else if (sample.at >= slow.to && !b)
        b = &sample;
    }
    if (!a || !b)
      return; // no reading before and after this frame
    // Of each thread: the time it had something to do and was in no wait we know of, and what it ran.
    double due[MainThreadCount] = {}, exactDue[MainThreadCount] = {}, exact[MainThreadCount] = {};
    bool exactly[MainThreadCount] = {true, true};
    for (const auto &f : m_frames) {
      const auto &h = f.host;
      const auto &r = h.waited;
      const double waits = r.fence + r.acquire + r.queueLock + r.queuePresent;
      const auto put = [&](MainThread thread, int64_t from, double length, double work, double processor) {
        const int64_t to = from + nanoseconds(length);
        if (length <= 0)
          return;
        due[thread] += work * std::max(0.0, milliseconds(std::max(from, a->at), std::min(to, b->at))) / length;
        if (from >= slow.to || to <= slow.from)
          return;
        exactDue[thread] += work; // these frames whole
        exact[thread] += processor;
        exactly[thread] = exactly[thread] && processor >= 0;
      };
      put(HostThread, h.entered, h.interval,
          std::max(0.0, h.interval - h.mutex - h.wait - h.sleep - (h.renderThread ? 0 : waits)), h.processor);
      if (h.renderThread && r.ended)
        put(RenderingThread, r.began, milliseconds(r.began, r.ended),
            std::max(0.0, milliseconds(r.began, r.ended) - waits), r.processor);
    }
    // exact: of the frames it touches, whole. Else between two readings around it,
    // which some systems give in steps of 10 to 16 ms.
    static constexpr const char *names[] = {"host", "render"};
    double both = 0;
    bool known = true;
    for (int i = 0; i < MainThreadCount; ++i) {
      const bool sampled = a->ids[i] == b->ids[i] && a->threads[i] >= 0 && b->threads[i] >= 0;
      const double ran = sampled ? b->threads[i] - a->threads[i] : -1;
      if (sampled)
        both += ran;
      else if (b->ids[i])
        known = false;
      const bool exactOne = exactly[i] && exactDue[i] > 0;
      if (!exactOne && !b->ids[i])
        continue;
      const double work = exactOne ? exactDue[i] : due[i], had = exactOne ? exact[i] : knownIf(sampled, ran);
      Row row("SlowThread");
      row.count("frame", slow.frame)
          .text("thread", names[i])
          .number("workMs", work)
          .number("ranMs", had)
          .number("notRunningMs", had <= work  ? work - had
                                  : had > work ? 0
                                               : notKnown)
          .yes("exact", exactOne);
      if (!exactOne)
        row.number("inMs", milliseconds(a->at, b->at));
      lines.push_back(row);
    }
    const bool all = known && a->process >= 0 && b->process >= 0;
    lines.push_back(
        Row("SlowThread")
            .count("frame", slow.frame)
            .text("thread", "all others")
            .number("ranMs", knownIf(all, std::max(0.0, b->process - a->process - both)))
            .number("pageFaults", knownIf(a->faults >= 0 && b->faults >= 0, double(b->faults - a->faults)), 0)
            .number("inMs", milliseconds(a->at, b->at)));
  }

  bool Spikes::passRows(const Shown &slow, std::vector<std::string> &lines) const {
    for (const auto &timed : m_timed) {
      if (timed.frame != slow.frame)
        continue;
      struct Longer {
        const std::string *name;
        double here, usually;
      };
      std::vector<Longer> longer;
      for (const auto &[name, i] : m_passes) {
        const double here = i < timed.milliseconds.size() ? timed.milliseconds[i] : 0, usually = m_usualPasses[i];
        if (here > slowTimes * usually && here > usually + .02 * slow.median)
          longer.push_back({&name, here, usually});
      }
      std::sort(longer.begin(), longer.end(), [](auto &a, auto &b) { return a.here - a.usually > b.here - b.usually; });
      for (const auto &pass : longer)
        lines.push_back(Row("SlowPass")
                            .count("frame", slow.frame)
                            .text("pass", *pass.name)
                            .number("ms", pass.here)
                            .number("usualMs", pass.usually));
      return true;
    }
    return false;
  }

  std::vector<std::string> Spikes::explain(const Shown &slow, const std::vector<Piece> &pieces, const LaidOut &laid,
                                           std::string &cause) const {
    const auto &parts = laid.parts;
    const auto &usual = m_usual.parts();
    const double rest = std::max(0.0, laid.unknown);
    size_t worst = 0;
    for (size_t i = 1; i < partCount; ++i)
      if (parts.at(i) - usual.at(i) > parts.at(worst) - usual.at(worst))
        worst = i;
    std::string evidence;
    const char *longestCall = nullptr;
    double longestCallMs = 0;
    const Piece *longest = nullptr;
    if (slow.repeated)
      cause = "shaders being prepared";
    else if (pieces.empty() || rest > parts.at(worst))
      cause = "unknown";
    else {
      cause = m_table.path(m_table.deepest(parts, usual, uint32_t(worst)));
      for (const auto &piece : pieces)
        if (size_t(piece.part) == worst && (!longest || piece.milliseconds > longest->milliseconds))
          longest = &piece;
      // Our own work inside it, then on other threads; what is narrowest first.
      const auto within = [&](bool sameThread) {
        for (const auto step :
             {Cause::Swapchain, Cause::Free, Cause::Allocate, Cause::Compile, Cause::ModLoad, Cause::Host}) {
          const double share = covered(*longest, step, sameThread);
          if (share < .5)
            continue;
          evidence = std::string(nameOf(step)) + " for " + std::to_string(int(100 * std::min(share, 1.0) + .5)) +
                     " % of it, " + (sameThread ? "on the same thread" : "at the same time on another thread");
          cause += std::string(sameThread ? ": " : ", with ") + nameOf(step) + (sameThread ? "" : " on another thread");
          return true;
        }
        return false;
      };
      if (!within(true) && driver(Part(worst)))
        within(false);
      if (Part(worst) == Part::Calls || Part(worst) == Part::Host)
        for (const auto &[f, inside] : m_frames)
          if (f.entered <= longest->from && f.entered + nanoseconds(f.interval) >= longest->to &&
              f.apiLongest > .1 * longest->milliseconds) {
            longestCall = f.apiLongestName;
            longestCallMs = f.apiLongest;
          }
    }

    double card = notKnown;
    for (const auto &f : m_frames)
      if (f.host.waited.card.measured && f.host.waited.card.frame == slow.frame)
        card = f.host.waited.card.busy;
    std::vector<std::string> passes, lines;
    const bool timed = passRows(slow, passes);
    Row head("Slow");
    head.count("frame", slow.frame).number("ms", slow.interval).number("usualMs", slow.median).number("cardMs", card);
    head.text("cause", cause);
    if (!evidence.empty())
      head.text("evidence", evidence);
    if (longestCall)
      head.text("longestCall", longestCall).number("longestCallMs", longestCallMs);
    if (slow.repeated)
      head.count("lastPictureRepeated", slow.repeated);
    head.yes("passesTimed", timed);
    if (parts.dropped)
      head.count("partsNotRecorded", parts.dropped);
    lines.push_back(head);
    // The parts, longest first. With what no part covers they add up to the frame.
    const auto row = [&](const char *tag) { return Row(tag).count("frame", slow.frame); };
    std::vector<uint32_t> tops(partCount);
    for (uint32_t i = 0; i < partCount; ++i)
      tops[i] = i;
    m_table.rows(lines, [&] { return row("SlowPart"); }, parts, &usual, tops, .02 * slow.median);
    lines.push_back(row("SlowPart").text("path", "not accounted for").number("ms", rest));
    for (size_t i = 0; i < m_table.counts().size(); ++i)
      if (parts.countAt(i) > 0)
        lines.push_back(row("SlowCount")
                            .text("name", m_table.counts()[i])
                            .number("value", parts.countAt(i))
                            .number("usual", usual.countAt(i)));
    lines.insert(lines.end(), passes.begin(), passes.end());
    processorRows(slow, lines);
    if (longest && (Part(worst) == Part::Calls || Part(worst) == Part::Host))
      meanwhileRows(slow, *longest, lines);
    // Everything of ours and the host's that ran meanwhile, on whichever thread:
    // the whole length, summed over the threads.
    for (size_t c = 0; c < causeCount; ++c) {
      uint32_t count = 0;
      double sum = 0;
      uint64_t bytes = 0;
      const Step *longest = nullptr;
      for (const auto &step : m_steps) {
        if (size_t(step.cause) != c || step.ended <= slow.from || step.began >= slow.to)
          continue;
        ++count;
        sum += milliseconds(step.began, step.ended);
        bytes += step.bytes;
        if (!longest || step.ended - step.began > longest->ended - longest->began)
          longest = &step;
      }
      if (!count || Cause(c) == Cause::Present)
        continue;
      Row beside = row("SlowBeside").text("kind", nameOf(Cause(c))).count("times", count).number("ms", sum);
      if (bytes)
        beside.number("MiB", double(bytes) / 1048576, 1);
      if (longest->detail[0])
        beside.text("longest", longest->detail).number("longestMs", milliseconds(longest->began, longest->ended));
      lines.push_back(beside);
    }
    return lines;
  }

  void Spikes::advance(int64_t now, uint64_t most, std::vector<std::string> &lines, bool atOnce) {
    while (!m_pending.empty()) {
      const auto &slow = m_pending.front();
      // The frame's own record comes with the next call of Present but one,
      // the card's time for it two frames later. Not for ever.
      const bool card = !slow.slow || m_cardFrame >= slow.frame || (!m_cardFrame && m_renderedFrame >= slow.frame);
      const bool sampled = !slow.slow || m_samples.empty() || m_samples.back().at >= slow.to;
      if (!atOnce && !(m_renderedFrame >= slow.frame && card && sampled) && milliseconds(slow.to, now) < 2000)
        return;
      const auto pieces = layOut(slow);
      m_laidOut.push_back(add(slow, pieces));
      m_laidOut.back().waited = slow.repeated != 0;
      m_laidOut.back().slow = slow.slow;
      if (slow.slow) {
        std::string cause;
        const auto rows = explain(slow, pieces, m_laidOut.back(), cause);
        for (auto *counts : {&m_window, &m_all}) {
          ++counts->explained;
          auto &sum = counts->causes[cause];
          ++sum.count;
          sum.lost += slow.interval - slow.median;
        }
        if (m_window.logged < most || slow.interval > m_window.longestLogged) {
          ++m_window.logged;
          ++m_all.logged;
          m_window.longestLogged = std::max(m_window.longestLogged, slow.interval);
          lines.insert(lines.end(), rows.begin(), rows.end());
        }
      }
      m_pending.pop_front();
    }
  }
} // namespace remix::perf
