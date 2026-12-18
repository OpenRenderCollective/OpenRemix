#include "scene/light_gather.h"
#include <algorithm>

namespace remix::scene {
  const std::vector<SphereLight> &LightGather::gather(std::span<const SphereLight> spheres, const TraceFrame &frame,
                                                      const StaticScene *statics, EmissionHistory &history,
                                                      const Settings &settings, LightBvh::InputChanges &changes) {
    changes.serial = ++m_serial;
    changes.previous = 0;
    changes.appended = 0;
    changes.ranges.clear();
    const bool sameSettings = m_valid && settings == m_settings;
    m_next.clear();
    m_nextRun.clear();
    m_nextHeld.clear();
    if (!sameSettings || !settings.emissiveLights)
      forgetRuns();
    else if (m_oldestAbsent != ~0ull && m_serial - m_oldestAbsent > kForget) {
      // Together, so that the layout changes once and not once a run.
      std::erase_if(m_runs, [&](const Run &run) { return m_serial - run.seen > kForget / 2; });
      m_runIndex.clear();
      for (uint32_t h = 0; h < m_runs.size(); ++h)
        m_runIndex.emplace(m_runs[h].key, h);
    }
    m_fresh.clear();
    m_staging.clear();
    // Last frame's part at this place, when it is this one's source unchanged.
    const auto kept = [&](const Segment &segment) -> const Segment * {
      const size_t index = m_next.size();
      if (!sameSettings || index >= m_segments.size())
        return nullptr;
      const auto &old = m_segments[index];
      return old.source == segment.source && old.token == segment.token && old.dynamic == segment.dynamic ? &old
                                                                                                           : nullptr;
    };
    const auto add = [&](Segment segment, uint32_t fresh) {
      if (fresh != ~0u)
        segment.count = uint32_t(m_staging.size() - fresh);
      m_next.push_back(segment);
      m_fresh.push_back(fresh);
      if (m_nextRun.size() < m_next.size())
        m_nextRun.push_back(~0u);
    };
    // The spheres, every frame (a game's lights move and blink).
    m_staging.insert(m_staging.end(), spheres.begin(), spheres.end());
    add({}, 0);
    if (settings.emissiveLights) {
      const auto take = [&](SphereLight light, bool animated, uint64_t layout) {
        if (animated)
          history.apply(light, layout);
        if (light.radius > 1e-8f)
          m_staging.push_back(light);
      };
      if (statics)
        for (const uint32_t slot : statics->emitting()) {
          const auto &unit = statics->units()[slot];
          Segment segment{reinterpret_cast<const void *>(uintptr_t(slot) + 1), unit.generation};
          const auto *old = kept(segment);
          if (old)
            segment.animated = old->animated;
          else
            for (const auto &emitter : unit.emitters)
              segment.animated |= settings.filterEmission && emitter.animated;
          // Filtered emission changes every frame: gathered again.
          if (old && !segment.animated) {
            segment.count = old->count;
            add(segment, ~0u);
            continue;
          }
          const auto fresh = uint32_t(m_staging.size());
          for (const auto &emitter : unit.emitters)
            take(emitter.light, settings.filterEmission && emitter.animated, emitter.layout);
          add(segment, fresh);
        }
      const auto gatherRun = [&](const TraceFrame::EmitterRun &run, bool dynamic) {
        Segment segment{run.lights.get(), 0, 0, 0, run.animated, dynamic};
        m_nextHeld.push_back(run.lights);
        if (const auto *old = kept(segment); old && !run.animated) {
          segment.count = old->count;
          add(segment, ~0u);
          return;
        }
        const auto fresh = uint32_t(m_staging.size());
        const auto &source = *run.lights;
        for (size_t i = 0; i < source.size(); ++i) {
          auto light = source[i];
          light.dynamic = dynamic;
          take(light, run.animated, run.animated ? (*run.reduction)[i].layout : 0);
        }
        add(segment, fresh);
      };
      // The runs, each in the place it took when first seen (m_runs).
      for (auto &held : m_runs)
        held.pending = ~0u;
      m_unheld.clear();
      for (uint32_t r = 0; r < frame.emitters.size(); ++r) {
        const auto &run = frame.emitters[r];
        if (run.lights->empty())
          continue;
        const auto &first = run.lights->front();
        // A surface drawn twice in a frame is two runs: the next key. Only a
        // dynamic instance's run is given a place (others may join the static
        // set, whose lights are gathered above); one that returns is not yet
        // known as dynamic in its first frame, and takes its place all the same.
        uint64_t key[] = {first.group, first.triangle, 0};
        for (;; ++key[2]) {
          const uint64_t hash = hashBytes(key, sizeof(key));
          auto found = m_runIndex.find(hash);
          if (found == m_runIndex.end()) {
            if (!run.dynamic) {
              m_unheld.push_back(r);
              break;
            }
            found = m_runIndex.emplace(hash, uint32_t(m_runs.size())).first;
            m_runs.push_back({hash});
          }
          auto &held = m_runs[found->second];
          if (held.pending != ~0u)
            continue;
          held.pending = r;
          held.seen = m_serial;
          break;
        }
      }
      // Those without a place first: a run seen for the first time is then
      // the input's end (LightBvh::InputChanges::appended).
      for (const uint32_t r : m_unheld)
        gatherRun(frame.emitters[r], frame.emitters[r].dynamic);
      for (uint32_t h = 0; h < m_runs.size(); ++h) {
        auto &held = m_runs[h];
        m_nextRun.push_back(h);
        if (held.pending == ~0u) {
          // Out of the host's view: its lights stay, unlit.
          Segment segment{&m_runs, held.key, 0, held.count};
          if (!kept(segment)) {
            const auto fresh = uint32_t(m_staging.size());
            for (uint32_t k = 0; k < held.count; ++k) {
              auto light = m_lights[held.first + k];
              std::fill_n(light.radiance, 3, 0.f);
              m_staging.push_back(light);
            }
            add(segment, fresh);
          } else
            add(segment, ~0u);
          continue;
        }
        gatherRun(frame.emitters[held.pending], true);
      }
    }

    // The layout is last frame's when every part kept its place and size;
    // parts after those (runs given a place this frame) are appended.
    bool sameLayout = sameSettings && m_next.size() >= m_segments.size() && !m_segments.empty();
    for (size_t s = 0; sameLayout && s < m_segments.size(); ++s)
      sameLayout = m_next[s].count == m_segments[s].count;
    for (size_t s = m_segments.size(); sameLayout && s < m_next.size(); ++s)
      sameLayout = m_nextRun[s] != ~0u && m_fresh[s] != ~0u;
    if (sameLayout) {
      // In place: the parts gathered again are compared with what they replace.
      for (size_t s = 0; s < m_segments.size(); ++s) {
        auto &segment = m_next[s];
        segment.first = m_segments[s].first;
        if (m_fresh[s] == ~0u)
          continue;
        for (uint32_t k = 0; k < segment.count; ++k) {
          const auto &light = m_staging[m_fresh[s] + k];
          auto &held = m_lights[segment.first + k];
          if (held == light)
            continue;
          held = light;
          const uint32_t index = segment.first + k;
          if (!changes.ranges.empty() && changes.ranges.back().second == index)
            ++changes.ranges.back().second;
          else
            changes.ranges.emplace_back(index, index + 1);
        }
      }
      for (size_t s = m_segments.size(); s < m_next.size(); ++s) {
        auto &segment = m_next[s];
        segment.first = uint32_t(m_lights.size());
        const auto *from = m_staging.data() + m_fresh[s];
        m_lights.insert(m_lights.end(), from, from + segment.count);
        changes.appended += segment.count;
      }
      changes.previous = m_serial - 1;
    } else {
      // A new layout: kept parts are copied from last frame's input.
      m_spare.clear();
      for (size_t s = 0; s < m_next.size(); ++s) {
        auto &segment = m_next[s];
        const auto first = uint32_t(m_spare.size());
        if (m_fresh[s] == ~0u) {
          const auto *from = m_lights.data() + m_segments[s].first;
          m_spare.insert(m_spare.end(), from, from + segment.count);
        } else {
          const auto *from = m_staging.data() + m_fresh[s];
          m_spare.insert(m_spare.end(), from, from + segment.count);
        }
        segment.first = first;
      }
      m_lights.swap(m_spare);
    }
    m_oldestAbsent = ~0ull;
    for (size_t i = 0; i < m_next.size(); ++i)
      if (m_nextRun[i] != ~0u) {
        auto &held = m_runs[m_nextRun[i]];
        held.first = m_next[i].first;
        held.count = m_next[i].count;
        if (held.pending == ~0u)
          m_oldestAbsent = std::min(m_oldestAbsent, held.seen);
      }
    m_segments.swap(m_next);
    m_held.swap(m_nextHeld);
    m_settings = settings;
    m_valid = true;
    return m_lights;
  }

  void LightGather::forgetRuns() {
    m_runs.clear();
    m_runIndex.clear();
    m_oldestAbsent = ~0ull;
  }
} // namespace remix::scene
