#include "platform/perf_parts.h"
#include "platform/perf_host.h"
#include <algorithm>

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
  } // namespace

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
    if (parent == uint32_t(Part::Calls) && !text.empty() && text.find(' ') == text.npos) {
      // A call by its function's name.
      if (text.starts_with("remixapi_"))
        text.remove_prefix(9);
      {
        name = text;
        name[0] = name[0] >= 'a' && name[0] <= 'z' ? char(name[0] - 'a' + 'A') : name[0];
      }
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
      const bool top = zone.parent == ZoneTimes::none, own = host::isKept(zone.name);
      const bool inHosts = !top && host::isKept(times.zones[zone.parent].name);
      const auto ms = float(tickMilliseconds(zone.ticks));
      // The host's own parts lie in its own time. A call that it makes within
      // one goes to the calls, and is taken out of the parts around it.
      const auto around = own && top                 ? uint32_t(Part::Host)
                          : top || (inHosts && !own) ? uint32_t(otherwise)
                                                     : ids[zone.parent];
      const uint32_t id = ids[i] = child(around, zone.name);
      grow(out.calls, id + 1);
      grow(out.milliseconds, id + 1);
      if (inHosts && !own)
        for (auto at = zone.parent; at != ZoneTimes::none && host::isKept(times.zones[at].name);
             at = times.zones[at].parent)
          out.milliseconds[ids[at]] -= ms;
      if (id < partCount)
        continue; // measured as a part
      out.calls[id] += float(zone.calls);
      out.milliseconds[id] += ms;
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

  uint32_t PartTable::deepest(const FrameParts &parts, const FrameParts &usual, uint32_t id) const {
    const double beyond = parts.at(id) - usual.at(id);
    for (const uint32_t inside : children(id))
      if (const double here = parts.at(inside) - usual.at(inside); here > 0 && here >= .5 * beyond)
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

  void groupRows(std::vector<std::string> &lines, const PartTable &table, const std::vector<LaidOut> &pictures) {
    std::vector<const LaidOut *> sorted, slow;
    double waited = 0;
    for (const auto &picture : pictures)
      if (picture.waited)
        waited += picture.interval;
      else {
        sorted.push_back(&picture);
        if (picture.slow)
          slow.push_back(&picture);
      }
    const size_t count = sorted.size();
    if (count < 40) {
      lines.push_back(Row("Group").text("group", "n/a: too few pictures").count("pictures", count));
      return;
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](auto *a, auto *b) { return a->interval < b->interval; });
    double usualInterval, usualUnknown;
    const auto usual = meanOf({sorted.begin() + ptrdiff_t(count / 4), sorted.begin() + ptrdiff_t(count - count / 4)},
                              usualInterval, usualUnknown);
    {
      Row row("Group");
      row.text("group", "usual").count("pictures", count - 2 * (count / 4)).number("ms", usualInterval);
      if (count < pictures.size())
        row.count("withoutThoseThatWaitedForShaders", pictures.size() - count).number("theirMs", waited, 0);
      lines.push_back(row);
    }
    const auto group = [&](const char *name, const std::vector<const LaidOut *> &slow) {
      if (slow.empty()) {
        lines.push_back(Row("Group").text("group", name).count("pictures", 0));
        return;
      }
      double interval, unknown;
      const auto mean = meanOf(slow, interval, unknown);
      const double beyond = interval - usualInterval;
      lines.push_back(Row("Group")
                          .text("group", name)
                          .count("pictures", slow.size())
                          .number("ms", interval)
                          .number("moreMs", beyond)
                          .number("moreTogetherMs", beyond * double(slow.size()), 0));
      struct Lost {
        std::string path;
        double here, usually;
      };
      std::vector<Lost> rows;
      for (uint32_t id = 0; id < table.size(); ++id) {
        const double here = table.self(mean, id), usually = table.self(usual, id);
        const bool more = std::any_of(table.children(id).begin(), table.children(id).end(),
                                      [&](uint32_t inside) { return mean.at(inside) > 0 || usual.at(inside) > 0; });
        if (here != 0 || usually != 0)
          rows.push_back({table.path(id) + (more ? " > not named" : ""), here, usually});
      }
      rows.push_back({"not accounted for", unknown, usualUnknown});
      std::stable_sort(rows.begin(), rows.end(),
                       [](const Lost &a, const Lost &b) { return a.here - a.usually > b.here - b.usually; });
      const auto put = [&](const std::string &path, double here, double usually) {
        lines.push_back(Row("GroupPart")
                            .text("group", name)
                            .text("path", path)
                            .number("ms", here)
                            .number("usualMs", usually)
                            .number("moreMs", here - usually));
      };
      double here = 0, usually = 0;
      size_t shown = 0;
      for (const auto &row : rows)
        if (shown < 12 && row.here - row.usually >= .02 * beyond && row.here > row.usually) {
          put(row.path, row.here, row.usually);
          ++shown;
        } else
          here += row.here, usually += row.usually;
      put("everything else", here, usually);
      // What there was more of.
      std::vector<std::pair<double, size_t>> more;
      for (size_t i = 0; i < table.counts().size(); ++i)
        if (const double here = mean.countAt(i), usually = usual.countAt(i); here >= 1 && here > 1.5 * usually)
          more.emplace_back(here / (usually + 1), i);
      std::stable_sort(more.begin(), more.end(), [](auto &a, auto &b) { return a.first > b.first; });
      for (size_t i = 0; i < std::min<size_t>(more.size(), 8); ++i)
        lines.push_back(Row("GroupCount")
                            .text("group", name)
                            .text("name", table.counts()[more[i].second])
                            .number("value", mean.countAt(more[i].second))
                            .number("usual", usual.countAt(more[i].second)));
    };
    group("slow", slow);
    group("slowest 5 %", {sorted.end() - ptrdiff_t(std::max<size_t>(1, count / 20)), sorted.end()});
    group("slowest 1 %", {sorted.end() - ptrdiff_t(std::max<size_t>(1, count / 100)), sorted.end()});
  }
} // namespace remix::perf
