#include "platform/perf_parts.h"
#include "platform/perf_text.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <numeric>

namespace remix::perf {
  namespace {
    void grow(std::vector<float> &values, size_t size) {
      if (values.size() < size)
        values.resize(size);
    }
    void add(std::vector<float> &to, const std::vector<float> &from, double share) {
      grow(to, from.size());
      for (size_t i = 0; i < from.size(); ++i)
        to[i] += float(from[i] * share);
    }
    // "x12 ", for what was done more than once a frame.
    std::string times(double calls) {
      return calls >= 9.5 ? format(" x%.0f", calls) : calls >= 1.05 ? format(" x%.3g", calls) : "";
    }
  } // namespace

  std::string shortName(std::string_view pass) {
    // The tracer's own range around its passes: its self time is what lies between them.
    if (pass == "Path tracer: barriers, copies, other")
      return "PathTracerBetweenPasses";
    std::string out;
    bool start = true;
    for (const char c : pass) {
      const bool letter = std::isalnum(static_cast<unsigned char>(c)) || c == '_';
      if (letter)
        out += start ? char(std::toupper(static_cast<unsigned char>(c))) : c;
      start = !letter;
    }
    return out.empty() ? "Unnamed" : out;
  }

  void FrameParts::add(const FrameParts &from, double share) {
    perf::add(milliseconds, from.milliseconds, share);
    perf::add(calls, from.calls, share);
    perf::add(counts, from.counts, share);
    dropped += from.dropped;
  }

  PartTable::PartTable() {
    for (size_t i = 0; i < partCount; ++i)
      m_entries.push_back({partNames[i], none, Part(i), {}});
  }

  uint32_t PartTable::child(uint32_t parent, const char *literal) {
    const auto [place, added] = m_known.try_emplace({parent, literal}, none);
    if (!added)
      return place->second;
    std::string_view text = literal;
    for (uint32_t i = 0; i < partCount; ++i)
      if (text == partNames[i])
        return place->second = i;
    std::string name;
    if (parent == uint32_t(Part::Calls) && text.find(' ') == text.npos) {
      // A call by its function's name.
      if (text.starts_with("remixapi_"))
        text.remove_prefix(9);
      name = shortName(text);
    } else
      name = text == "Path tracer: barriers, copies, other" ? "path tracer" : std::string(text);
    for (const uint32_t id : m_entries[parent].children)
      if (m_entries[id].name == name)
        return place->second = id;
    const auto id = uint32_t(m_entries.size());
    m_entries.push_back({std::move(name), parent, m_entries[parent].top, {}});
    m_entries[parent].children.push_back(id);
    return place->second = id;
  }

  void PartTable::read(const ZoneTimes &times, Part otherwise, FrameParts &out) {
    std::vector<uint32_t> ids(times.zones.size());
    for (size_t i = 0; i < times.zones.size(); ++i) {
      const auto &zone = times.zones[i];
      const uint32_t id = ids[i] =
          child(zone.parent == ZoneTimes::none ? uint32_t(otherwise) : ids[zone.parent], zone.name);
      grow(out.calls, id + 1);
      grow(out.milliseconds, id + 1);
      if (id < partCount)
        continue; // measured as a part
      out.calls[id] += float(zone.calls);
      out.milliseconds[id] += float(tickMilliseconds(zone.ticks));
    }
    for (const auto &count : times.counts) {
      const auto [place, added] = m_knownCounts.try_emplace(count.name, 0);
      if (added) {
        const auto same = std::find(m_countNames.begin(), m_countNames.end(), count.name);
        place->second = uint32_t(same - m_countNames.begin());
        if (same == m_countNames.end())
          m_countNames.push_back(count.name);
      }
      grow(out.counts, place->second + 1);
      out.counts[place->second] += float(count.value);
    }
    out.dropped += times.dropped;
  }

  std::string amountText(std::string_view name, double value) {
    if (name.starts_with("bytes"))
      return value >= 1048576 ? format("%.1f MB", value / 1048576) : format("%.1f KB", value / 1024);
    return value >= 100 || std::abs(value - std::round(value)) < .005 ? format("%.0f", value) : format("%.2f", value);
  }

  FrameParts PartTable::read(const HostFrame &frame) {
    FrameParts out;
    out.milliseconds.resize(partCount);
    const auto take = [&](Part part, int64_t, int64_t, double ms) { out.milliseconds[size_t(part)] += float(ms); };
    hostParts(frame, take);
    if (frame.waited.ended) {
      renderParts(frame.waited, take);
      if (!frame.renderThread) { // the frame was rendered within the call
        auto &setup = out.milliseconds[size_t(Part::Setup)];
        setup = std::max(0.f, setup - float(double(frame.waited.ended - frame.waited.began) / 1e6));
      }
    }
    if (frame.zones)
      read(*frame.zones, Part::Calls, out);
    if (frame.waited.zones)
      read(*frame.waited.zones, Part::Rest, out);
    return out;
  }

  std::string PartTable::path(uint32_t id) const {
    return parent(id) == none ? name(id) : path(parent(id)) + " > " + name(id);
  }

  double PartTable::self(const FrameParts &parts, uint32_t id) const {
    double left = parts.at(id);
    for (const uint32_t inside : children(id))
      left -= parts.at(inside);
    return left;
  }

  std::string PartTable::text(const FrameParts &parts, const FrameParts *usual, uint32_t id, double least) const {
    std::string text = name(id) + times(parts.callsAt(id)) + format(" %.*f", least < .1 ? 2 : 1, parts.at(id));
    if (usual)
      text += format(" (usually %.1f)", usual->at(id));
    std::vector<uint32_t> inside;
    double smaller = 0;
    bool any = false;
    for (const uint32_t part : children(id)) {
      any = any || parts.at(part) > 0;
      if (parts.at(part) >= least)
        inside.push_back(part);
      else
        smaller += parts.at(part);
    }
    if (!any || parts.at(id) < least)
      return text;
    std::stable_sort(inside.begin(), inside.end(), [&](uint32_t a, uint32_t b) { return parts.at(a) > parts.at(b); });
    text += " [";
    for (const uint32_t part : inside)
      text += this->text(parts, usual, part, least) + ", ";
    const int digits = least < .1 ? 2 : 1;
    if (smaller >= least / 10)
      text += format("smaller %.*f, ", digits, smaller);
    // (Below zero, beyond the clocks' rounding: said as it is.)
    const double left = self(parts, id);
    return text + format("not named %.*f]", digits, left > -.1 ? std::max(0.0, left) : left);
  }

  uint32_t PartTable::deepest(const FrameParts &parts, const FrameParts &usual, uint32_t id) const {
    const double beyond = parts.at(id) - usual.at(id);
    for (const uint32_t inside : children(id))
      if (const double here = parts.at(inside) - usual.at(inside); here > .5 && here >= .5 * beyond)
        return deepest(parts, usual, inside);
    return id;
  }

  void Usual::learn(const FrameParts &frame) {
    ++m_learned;
    const auto learn = [&](std::vector<float> &usual, const std::vector<float> &values) {
      grow(usual, values.size());
      for (size_t i = 0; i < usual.size(); ++i)
        usual[i] = float(follow(usual[i], i < values.size() ? values[i] : 0, m_learned));
    };
    learn(m_parts.milliseconds, frame.milliseconds);
    learn(m_parts.counts, frame.counts);
  }

  namespace {
    FrameParts meanOf(const std::vector<const LaidOut *> &pictures, double &interval, double &unknown) {
      FrameParts mean;
      interval = unknown = 0;
      const double share = 1 / double(std::max<size_t>(1, pictures.size()));
      for (const auto *picture : pictures) {
        mean.add(picture->parts, share);
        interval += picture->interval * share;
        unknown += picture->unknown * share;
      }
      return mean;
    }
  } // namespace

  std::string slowText(const PartTable &table, const std::vector<LaidOut> &pictures) {
    std::vector<const LaidOut *> sorted;
    double waited = 0;
    for (const auto &picture : pictures)
      if (picture.waited)
        waited += picture.interval;
      else
        sorted.push_back(&picture);
    if (sorted.size() < 40)
      return format("[PerfSlow] n/a: only %zu pictures in this stretch", sorted.size());
    std::stable_sort(sorted.begin(), sorted.end(), [](auto *a, auto *b) { return a->interval < b->interval; });
    const size_t count = sorted.size();
    double usualInterval, usualUnknown;
    const auto usual = meanOf({sorted.begin() + ptrdiff_t(count / 4), sorted.begin() + ptrdiff_t(count - count / 4)},
                              usualInterval, usualUnknown);
    std::string text =
        format("[PerfSlow] %zu pictures, the usual one (mean of the middle half) %.2f ms", count, usualInterval);
    const auto group = [&](const std::string &name, size_t first) {
      const std::vector<const LaidOut *> slow(sorted.begin() + ptrdiff_t(first), sorted.end());
      if (slow.empty()) {
        text += " | " + name + ": none";
        return;
      }
      double interval, unknown;
      const auto mean = meanOf(slow, interval, unknown);
      const double beyond = interval - usualInterval;
      text += " | " + name +
              format(": %zu, mean %.2f ms, longer than the usual by %.0f ms together; a picture: ", slow.size(),
                     interval, beyond * double(slow.size()));
      struct Row {
        std::string name;
        double here, usually;
      };
      std::vector<Row> rows;
      for (uint32_t id = 0; id < table.size(); ++id) {
        const double here = table.self(mean, id), usually = table.self(usual, id);
        if (here < .005 && usually < .005 && here > -.005 && usually > -.005)
          continue;
        const bool more = std::any_of(table.children(id).begin(), table.children(id).end(),
                                      [&](uint32_t inside) { return mean.at(inside) > 0 || usual.at(inside) > 0; });
        rows.push_back({table.path(id) + (more ? ", not named" : ""), here, usually});
      }
      rows.push_back({"not accounted for", unknown, usualUnknown});
      std::stable_sort(rows.begin(), rows.end(),
                       [](const Row &a, const Row &b) { return a.here - a.usually > b.here - b.usually; });
      double left = beyond;
      size_t shown = 0;
      for (const auto &row : rows) {
        const double lost = row.here - row.usually;
        if (shown == 12 || lost < .05)
          break;
        ++shown;
        left -= lost;
        text += format("%s %+.2f (%.2f, usually %.2f); ", row.name.c_str(), lost, row.here, row.usually);
      }
      text += format("everything else %+.2f", left);
      // What there was more of.
      std::vector<std::pair<double, std::string>> more;
      for (size_t i = 0; i < table.counts().size(); ++i) {
        const double here = mean.countAt(i), usually = usual.countAt(i);
        if (here >= 1 && here > 1.5 * usually)
          more.emplace_back(here / (usually + 1), table.counts()[i] + " " + amountText(table.counts()[i], here) +
                                                      " (usually " + amountText(table.counts()[i], usually) + ")");
      }
      std::stable_sort(more.begin(), more.end(), [](auto &a, auto &b) { return a.first > b.first; });
      for (size_t i = 0; i < std::min<size_t>(more.size(), 8); ++i)
        text += (i ? ", " : "; more to do, a picture: ") + more[i].second;
    };
    if (sorted.size() < pictures.size())
      text += format(" (without %zu that waited %.0f ms for shaders)", pictures.size() - sorted.size(), waited);
    const double limit = 1000. / 60;
    group("over 16.7 ms", size_t(std::partition_point(sorted.begin(), sorted.end(),
                                                      [&](auto *picture) { return picture->interval <= limit; }) -
                                 sorted.begin()));
    group("the worst 5 %", count - std::max<size_t>(1, count / 20));
    return text + " | wall ms on the way to a picture: the host's thread until rendering begins, then the render "
                  "thread; the differences of a group add up to its mean's";
  }

  std::string partsText(const PartTable &table, const FrameParts &sum, uint64_t frames) {
    if (!frames)
      return "[PerfParts] n/a";
    FrameParts mean;
    mean.add(sum, 1 / double(frames));
    std::string text =
        format("[PerfParts] mean wall ms a frame over %llu frames | the host's thread: ", (unsigned long long)frames);
    double smaller = 0;
    bool first = true;
    for (uint32_t id = 0; id < partCount; ++id) {
      if (Part(id) == Part::Scene) {
        text += format("%ssmaller %.2f | rendering: ", first ? "" : ", ", smaller);
        smaller = 0;
        first = true;
      }
      if (mean.at(id) < .05) {
        smaller += mean.at(id);
        continue;
      }
      text += (first ? "" : ", ") + table.text(mean, nullptr, id, .05);
      first = false;
    }
    text += format("%ssmaller %.2f | to do, a frame: ", first ? "" : ", ", smaller);
    if (table.counts().empty())
      text += "n/a";
    for (size_t i = 0; i < table.counts().size(); ++i)
      text += (i ? ", " : "") + table.counts()[i] + " " + amountText(table.counts()[i], mean.countAt(i));
    if (sum.dropped)
      text += format(" | %u parts or counts NOT RECORDED for want of room", sum.dropped);
    return text + " | the two threads work beside each other: do not add them up";
  }
} // namespace remix::perf
