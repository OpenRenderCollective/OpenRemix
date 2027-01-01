#include "platform/perf_spikes.h"
#include "platform/perf_text.h"
#include <algorithm>
#include <numeric>
#include <utility>

namespace remix::perf {
  namespace {
    // A call into the driver or a wait for a lock: other threads can hold it up.
    bool driver(Part part) {
      switch (part) {
      case Part::Requests:
      case Part::Sleep:
      case Part::After:
      case Part::Game:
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
                                                        "a present",          "the swapchain being made again"};
      return names[size_t(cause)];
    }
    double milliseconds(int64_t from, int64_t to) { return double(to - from) / 1e6; }
    int64_t nanoseconds(double milliseconds) { return int64_t(milliseconds * 1e6); }

  } // namespace

  void Spikes::Counts::add(const std::string &cause, double lost) {
    auto &c = causes[cause];
    ++c.count;
    c.lost += lost;
  }
  std::string Spikes::Counts::text() const {
    std::string out = format("spikes=%llu logged=%llu", (unsigned long long)spikes, (unsigned long long)logged);
    std::vector<std::pair<std::string, Cause>> sorted(causes.begin(), causes.end());
    std::sort(sorted.begin(), sorted.end(), [](auto &a, auto &b) { return a.second.lost > b.second.lost; });
    for (size_t i = 0; i < sorted.size(); ++i)
      out += format("%s%llu x %s, %.0f ms lost", i ? "; " : " (", (unsigned long long)sorted[i].second.count,
                    sorted[i].first.c_str(), sorted[i].second.lost);
    return out + (sorted.empty() ? "" : ")");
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
    // Until there is a usual time: anything the eye sees as a stop.
    const bool slow = m_recentCount < 30 ? interval > 50 : interval > 2 * usual && interval > usual + 5;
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
    if (m_frames.size() > 256)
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
    put("no pass", timings.untimedMilliseconds);
    ++m_learnedPasses;
    for (size_t i = 0; i < m_usualPasses.size(); ++i)
      m_usualPasses[i] = Usual::follow(m_usualPasses[i], frame.milliseconds[i], m_learnedPasses);
    m_timed.push_back(std::move(frame));
    if (m_timed.size() > 256)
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
  std::string Spikes::meanwhileText(const Piece &piece) const {
    std::array<double, partCount> sums{};
    for (const auto &f : m_frames)
      if (f.host.renderThread && f.host.waited.ended)
        renderParts(f.host.waited, [&](Part part, int64_t from, int64_t to, double) {
          const double shared = milliseconds(std::max(from, piece.from), std::min(to, piece.to));
          if (shared > 0)
            sums[size_t(part)] += shared;
        });
    std::string text;
    for (size_t i = 0; i < partCount; ++i)
      if (sums[i] >= .5)
        text += format("%s %.1f, ", partNames[i], sums[i]);
    return "the render thread meanwhile: " + text +
           format("nothing to do or less than 0.5 each %.1f",
                  std::max(0.0, milliseconds(piece.from, piece.to) -
                                    std::accumulate(sums.begin(), sums.end(), 0.0, [](double sum, double value) {
                                      return value >= .5 ? sum + value : sum;
                                    })));
  }

  std::string Spikes::processorText(const Shown &slow) const {
    // Between the last sample before the picture and the first one after it.
    const ProcessorSample *a = nullptr, *b = nullptr;
    for (const auto &sample : m_samples) {
      if (sample.at <= slow.from)
        a = &sample;
      else if (sample.at >= slow.to && !b)
        b = &sample;
    }
    if (!a || !b)
      return "processor time n/a: no reading before and after this frame";
    const double window = milliseconds(a->at, b->at);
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
    std::string text = format("processor time, read %.0f ms apart around this frame in steps of 10 to 16 ms (not "
                              "running: in a wait of its own that we do not know, or without a processor): ",
                              window);
    static constexpr const char *names[] = {"the game's thread", "the render thread"};
    double both = 0;
    bool known = true;
    for (int i = 0; i < MainThreadCount; ++i) {
      const bool sampled = a->ids[i] == b->ids[i] && a->threads[i] >= 0 && b->threads[i] >= 0;
      const double ran = sampled ? b->threads[i] - a->threads[i] : -1;
      if (sampled)
        both += ran;
      else if (b->ids[i])
        known = false;
      if (exactly[i] && exactDue[i] > 0)
        text += format("%s ran %.1f of the %.1f ms it had work in this frame and those it touches (exact), not "
                       "running %.1f; ",
                       names[i], exact[i], exactDue[i], std::max(0.0, exactDue[i] - exact[i]));
      else if (!b->ids[i])
        continue;
      else if (!sampled)
        text += format("%s n/a; ", names[i]);
      else
        text += format("%s ran %.0f of the %.0f ms it had work, not running %.0f; ", names[i], ran, due[i],
                       std::max(0.0, due[i] - ran));
    }
    text += known && a->process >= 0 && b->process >= 0
                ? format("all other threads together %.0f; ", std::max(0.0, b->process - a->process - both))
                : "all other threads n/a; ";
    return text + (a->faults >= 0 && b->faults >= 0
                       ? format("page faults of the whole program %lld", (long long)(b->faults - a->faults))
                       : "page faults n/a (this system does not count them)");
  }

  std::string Spikes::passesText(const Shown &slow) const {
    for (const auto &timed : m_timed) {
      if (timed.frame != slow.frame)
        continue;
      std::vector<std::pair<double, std::string>> longer;
      for (const auto &[name, i] : m_passes) {
        const double here = i < timed.milliseconds.size() ? timed.milliseconds[i] : 0, usually = m_usualPasses[i];
        if (here > 1.5 * usually && here > usually + .3)
          longer.emplace_back(here - usually, format("%s %.2f (usually %.2f)", name.c_str(), here, usually));
      }
      std::sort(longer.begin(), longer.end(), [](auto &a, auto &b) { return a.first > b.first; });
      std::string text;
      for (size_t i = 0; i < std::min<size_t>(longer.size(), 6); ++i)
        text += (i ? ", " : "") + longer[i].second;
      if (longer.size() > 6)
        text += format(" and %zu more", longer.size() - 6);
      return longer.empty() ? "the card's passes of this frame: none took clearly longer than usual"
                            : "the card's passes of this frame that took longer: " + text;
    }
    return "the card's passes of this frame n/a (it carried no pass timers, or they did not come back)";
  }

  std::string Spikes::explain(const Shown &slow, const std::vector<Piece> &pieces, const LaidOut &laid,
                              std::string &cause) const {
    const auto &parts = laid.parts;
    const auto &usual = m_usual.parts();
    const double rest = std::max(0.0, laid.unknown);
    size_t worst = 0;
    for (size_t i = 1; i < partCount; ++i)
      if (parts.at(i) - usual.at(i) > parts.at(worst) - usual.at(worst))
        worst = i;
    std::string evidence;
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
        for (const auto step : {Cause::Swapchain, Cause::Free, Cause::Allocate, Cause::Compile, Cause::ModLoad}) {
          const double share = covered(*longest, step, sameThread);
          if (share < .5)
            continue;
          evidence = format("%s for %.0f%% of it, %s", nameOf(step), 100 * share,
                            sameThread ? "on the same thread" : "at the same time on another thread");
          cause += std::string(sameThread ? ": " : ", with ") + nameOf(step) + (sameThread ? "" : " on another thread");
          return true;
        }
        return false;
      };
      if (!within(true) && driver(Part(worst)))
        within(false);
      if (Part(worst) == Part::Calls || Part(worst) == Part::Game)
        for (const auto &[f, inside] : m_frames)
          if (f.entered <= longest->from && f.entered + nanoseconds(f.interval) >= longest->to &&
              f.apiLongest > .1 * longest->milliseconds)
            evidence += format("%slongest single call %s %.1f ms", evidence.empty() ? "" : "; ", f.apiLongestName,
                               f.apiLongest);
    }

    double busy = -1;
    for (const auto &f : m_frames)
      if (f.host.waited.card.measured && f.host.waited.card.frame == slow.frame)
        busy = f.host.waited.card.busy;
    std::string text = format("[Spike] frame=%llu ms=%.2f median=%.2f gpuBusyEst=", (unsigned long long)slow.frame,
                              slow.interval, slow.median);
    text += busy >= 0 ? format("%.2f", busy) : "n/a";
    text += " cause=\"" + cause + "\"";
    if (!evidence.empty())
      text += " (" + evidence + ")";
    if (slow.repeated)
      text += format(" | the last picture was repeated %u times", slow.repeated);
    // The parts that matter, longest first; they add up to the frame with the
    // rest, and what is inside one adds up to it.
    std::vector<uint32_t> order;
    double smaller = 0;
    for (uint32_t i = 0; i < partCount; ++i)
      if (parts.at(i) >= .5)
        order.push_back(i);
      else
        smaller += parts.at(i);
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return parts.at(a) > parts.at(b); });
    text += " | wall ms: ";
    for (const uint32_t i : order)
      text += m_table.text(parts, &usual, i, .5) + ", ";
    text += format("smaller parts %.1f, not accounted for %.1f", smaller, rest);
    if (parts.dropped)
      text += format(" (%u parts NOT RECORDED for want of room)", parts.dropped);
    text += " | to do in it: ";
    bool any = false;
    for (size_t i = 0; i < m_table.counts().size(); ++i)
      if (parts.countAt(i) > 0) {
        const auto &name = m_table.counts()[i];
        text += (any ? ", " : "") + name + " " + amountText(name, parts.countAt(i)) + " (usually " +
                amountText(name, usual.countAt(i)) + ")";
        any = true;
      }
    if (!any)
      text += "n/a";
    text += " | " + passesText(slow) + " | " + processorText(slow);
    if (longest && (Part(worst) == Part::Calls || Part(worst) == Part::Game))
      text += " | " + meanwhileText(*longest);
    // Everything of ours that ran meanwhile, on whichever thread.
    std::string meanwhile;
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
      meanwhile += format("%s%s x%u %.1f ms", meanwhile.empty() ? "" : ", ", nameOf(Cause(c)), count, sum);
      if (bytes)
        meanwhile += format(" (%.1f MiB)", double(bytes) / 1048576);
      if (longest->detail[0])
        meanwhile += format(" (longest: %s %.1f)", longest->detail, milliseconds(longest->began, longest->ended));
    }
    return text +
           " | ran meanwhile, whole length, summed over threads: " + (meanwhile.empty() ? "nothing timed" : meanwhile);
  }

  void Spikes::advance(int64_t now, bool detailed, std::vector<Line> &lines) {
    while (!m_pending.empty()) {
      const auto &slow = m_pending.front();
      // The frame's own record comes with the next call of Present but one,
      // the card's time for it two frames later. Not for ever.
      const bool card = !slow.slow || m_cardFrame >= slow.frame || (!m_cardFrame && m_renderedFrame >= slow.frame);
      const bool sampled = !slow.slow || m_samples.empty() || m_samples.back().at >= slow.to;
      if (!(m_renderedFrame >= slow.frame && card && sampled) && milliseconds(slow.to, now) < 2000)
        return;
      const auto pieces = layOut(slow);
      m_laidOut.push_back(add(slow, pieces));
      m_laidOut.back().waited = slow.repeated != 0;
      if (!slow.slow) {
        m_pending.pop_front();
        continue;
      }
      std::string cause;
      const std::string text = explain(slow, pieces, m_laidOut.back(), cause);
      const double lost = slow.interval - slow.median;
      for (auto *counts : {&m_window, &m_all}) {
        ++counts->spikes;
        counts->add(cause, lost);
      }
      if (m_window.logged < (detailed ? linesPerWindowDetailed : linesPerWindow) ||
          slow.interval > m_window.longestLogged) {
        ++m_window.logged;
        ++m_all.logged;
        m_window.longestLogged = std::max(m_window.longestLogged, slow.interval);
        lines.push_back({text, true});
      }
      m_pending.pop_front();
    }
  }
} // namespace remix::perf
