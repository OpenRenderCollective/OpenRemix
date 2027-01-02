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
    else {
      // Together, so that the layout changes once and not once a run. Runs
      // of other than dynamic instances go when their unlit lights are many
      // (emitters of meshes made anew every frame).
      const bool forget = m_oldestAbsent != ~0ull && m_serial - m_oldestAbsent > kForget;
      const bool crowded = m_otherAbsent > std::max<size_t>(kOtherLights, m_lights.size() / 8);
      const bool forgetOther = m_oldestOtherAbsent != ~0ull && crowded;
      const bool forgetMany = m_oldestAbsent != ~0ull && m_serial - m_oldestAbsent > kForgetOther &&
                              m_absent > std::max<size_t>(kOtherLights, m_lights.size() - m_absent);
      // Those whose surface is gone need no age.
      bool forgetGone = false;
      if (const size_t many = std::max<size_t>(kOtherLights, m_lights.size() - m_absent); m_absent > many) {
        size_t lights = 0;
        for (const auto &run : m_runs)
          if (run.seen + 1 < m_serial && gone(run))
            lights += run.count;
        forgetGone = lights > many;
      }
      if (forget || forgetOther || forgetMany || forgetGone) {
        std::erase_if(m_runs, [&](const Run &run) {
          const uint64_t absent = m_serial - 1 - run.seen;
          return (forgetGone && absent && gone(run)) || (forget && absent >= kForget / 2) ||
                 (forgetMany && absent >= kForgetOther / 2) || (forgetOther && !run.dynamic && absent);
        });
        indexRuns();
      }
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
    // The spheres, every frame (a game's lights move and blink), each in its place.
    placeSpheres(spheres);
    for (size_t k = 0; k < m_spherePlaces.size(); ++k) {
      const auto &place = m_spherePlaces[k];
      auto light = place.light;
      const uint64_t identity[] = {k, 0x737068657265ull};
      light.id = hashBytes(identity, sizeof(identity)) | 1;
      if (place.seen != m_serial)
        std::fill_n(light.radiance, 3, 0.f);
      m_staging.push_back(light);
    }
    add({}, 0);
    if (settings.emissiveLights) {
      const auto take = [&](SphereLight light, bool animated, uint64_t layout) {
        if (animated)
          history.apply(light, layout);
        if (light.radius > 1e-8f)
          m_staging.push_back(light);
      };
      bool joinedStatics = false;
      if (statics)
        for (const uint32_t slot : statics->emitting()) {
          const auto &unit = statics->units()[slot];
          Segment segment{reinterpret_cast<const void *>(uintptr_t(slot) + 1), unit.lights};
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
          // A unit new to the set may be a surface that had a run's place
          // while it was drawn outside it: the place goes, or its unlit
          // lights would be the unit's a second time.
          if (!old && !m_runs.empty()) {
            uint64_t group = 0;
            for (const auto &emitter : unit.emitters) {
              if (emitter.light.group == group)
                continue;
              group = emitter.light.group;
              uint64_t key[] = {group, emitter.light.triangle, 0};
              for (;; ++key[2]) {
                const auto found = m_runIndex.find(hashBytes(key, sizeof(key)));
                if (found == m_runIndex.end())
                  break;
                m_runs[found->second].joined = joinedStatics = true;
              }
            }
          }
        }
      if (joinedStatics) {
        std::erase_if(m_runs, [](const Run &run) { return run.joined; });
        indexRuns();
      }
      const auto gatherRun = [&](const TraceFrame::EmitterRun &run, const Run &place) {
        Segment segment{run.lights.get(), place.group, 0, place.count, run.animated, place.dynamic};
        m_nextHeld.push_back(run.lights);
        if (!run.animated && kept(segment)) {
          add(segment, ~0u);
          return;
        }
        // Its lights by rank, each where that rank is in its place, and named by it.
        const auto &source = *run.lights;
        const auto fresh = uint32_t(m_staging.size());
        m_byRank.clear();
        bool ordered = true;
        for (uint32_t i = 0; i < source.size(); ++i)
          if (source[i].radius > 1e-8f) {
            ordered &= m_byRank.empty() || m_byRank.back().first < source[i].rank;
            m_byRank.emplace_back(source[i].rank, i);
          }
        if (!ordered)
          std::sort(m_byRank.begin(), m_byRank.end());
        const auto unlit = [&](SphereLight light) {
          std::fill_n(light.radiance, 3, 0.f);
          return light;
        };
        for (uint32_t k = 0; k < place.count; ++k) {
          if (k < m_byRank.size()) {
            const uint32_t i = m_byRank[k].second;
            m_staging.push_back(source[i]);
            if (run.animated)
              history.apply(m_staging.back(), (*run.reduction)[i].layout);
          } else
            m_staging.push_back(unlit(m_byRank.empty() ? m_lights[place.first + k] : source[m_byRank[0].second]));
          auto &light = m_staging.back();
          light.dynamic = place.dynamic;
          light.group = place.group;
          light.rank = k;
          light.id = place.group + 2 * uint64_t(k) + 1;
        }
        add(segment, fresh);
      };
      // The runs, each in the place it took when first seen (m_runs).
      for (auto &held : m_runs)
        held.pending = ~0u;
      const size_t known = m_runs.size();
      for (uint32_t r = 0; r < frame.emitters.size(); ++r) {
        const auto &run = frame.emitters[r];
        if (run.lights->empty())
          continue;
        const auto &first = run.lights->front();
        const auto sized = [&] {
          return uint32_t(std::count_if(run.lights->begin(), run.lights->end(),
                                        [](const SphereLight &light) { return light.radius > 1e-8f; }));
        };
        // A surface drawn twice in a frame is two runs: the next key. Every
        // run is given a place: an emitter of two triangles that was not a
        // dynamic instance's, coming and going, changed the layout each time,
        // 10 to 20 ms of the light tree with 125,000 lights. Once dynamic, a
        // run stays so (one that returns is not yet known as dynamic in its
        // first frame).
        uint64_t key[] = {first.group, first.triangle, 0};
        for (;; ++key[2]) {
          const uint64_t hash = hashBytes(key, sizeof(key));
          const auto place = [&] {
            const uint64_t identity[] = {++m_places, 0x72756eull};
            Run made;
            made.key = hash;
            made.group = hashBytes(identity, sizeof(identity)) | 1; // never 0 (sphere lights)
            made.triangle = first.triangle;
            made.count = sized();
            m_runs.push_back(std::move(made));
            return uint32_t(m_runs.size() - 1);
          };
          auto found = m_runIndex.find(hash);
          if (found == m_runIndex.end())
            found = m_runIndex.emplace(hash, place()).first;
          else if (const auto &old = m_runs[found->second];
                   old.pending == ~0u && run.lights->size() > old.count && sized() > old.count) {
            m_runs[found->second].vacant = true;
            found->second = place();
          }
          auto &held = m_runs[found->second];
          if (held.pending != ~0u)
            continue;
          held.surface = run.surface;
          held.pending = r;
          held.seen = m_serial;
          held.dynamic |= run.dynamic;
          break;
        }
      }
      takePlaces(frame, known);
      // A run seen for the first time is the input's end
      // (LightBvh::InputChanges::appended).
      for (uint32_t h = 0; h < m_runs.size(); ++h) {
        auto &held = m_runs[h];
        m_nextRun.push_back(h);
        if (held.pending == ~0u) {
          // Out of the host's view: its lights stay, unlit.
          Segment segment{&m_runs, held.group, 0, held.count};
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
        gatherRun(frame.emitters[held.pending], held);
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
    m_oldestAbsent = m_oldestOtherAbsent = ~0ull;
    m_otherAbsent = m_absent = 0;
    for (size_t i = 0; i < m_next.size(); ++i)
      if (m_nextRun[i] != ~0u) {
        auto &held = m_runs[m_nextRun[i]];
        held.first = m_next[i].first;
        held.count = m_next[i].count;
        if (held.pending == ~0u) {
          m_oldestAbsent = std::min(m_oldestAbsent, held.seen);
          m_absent += held.count;
          if (!held.dynamic) {
            m_oldestOtherAbsent = std::min(m_oldestOtherAbsent, held.seen);
            m_otherAbsent += held.count;
          }
        }
      }
    m_segments.swap(m_next);
    m_held.swap(m_nextHeld);
    m_settings = settings;
    m_valid = true;
    return m_lights;
  }

  bool LightGather::gone(const Run &run) {
    const std::weak_ptr<const Surface> none; // (a run that never had a surface is not known to be gone)
    const bool had = run.surface.owner_before(none) || none.owner_before(run.surface);
    return run.vacant || (had && run.surface.expired());
  }

  // The runs from `known` on are of surfaces seen for the first time.
  void LightGather::takePlaces(const TraceFrame &frame, size_t known) {
    if (known == m_runs.size() || m_runs.size() - known > kTakeOver)
      return;
    m_free.clear();
    for (uint32_t h = 0; h < known; ++h)
      if (m_runs[h].pending == ~0u && (m_runs[h].seen + 1 == m_serial || gone(m_runs[h])))
        m_free.push_back(h);
    if (m_free.empty())
      return;
    size_t kept = known;
    for (size_t n = known; n < m_runs.size(); ++n) {
      auto &made = m_runs[n];
      const float *at = frame.emitters[made.pending].lights->front().position;
      size_t best = m_free.size();
      double nearest = 0;
      for (size_t f = 0; f < m_free.size(); ++f) {
        const auto &old = m_runs[m_free[f]];
        if (old.triangle != made.triangle || old.dynamic < made.dynamic || old.count < made.count ||
            old.count > 2 * made.count + 8 || !old.count)
          continue;
        if (!gone(old) && (old.surface.owner_before(made.surface) || made.surface.owner_before(old.surface) ||
                           made.surface.expired()))
          continue;
        double distance = 0;
        for (unsigned c = 0; c < 3; ++c) {
          const double d = double(m_lights[old.first].position[c]) - at[c];
          distance += d * d;
        }
        if (best == m_free.size() || distance < nearest) {
          best = f;
          nearest = distance;
        }
      }
      if (best == m_free.size()) {
        if (kept != n)
          m_runs[kept] = std::move(made);
        m_runIndex[m_runs[kept].key] = uint32_t(kept);
        ++kept;
        continue;
      }
      const uint32_t h = m_free[best];
      m_free[best] = m_free.back();
      m_free.pop_back();
      auto &old = m_runs[h];
      if (const auto found = m_runIndex.find(old.key); found != m_runIndex.end() && found->second == h)
        m_runIndex.erase(found);
      old.key = made.key;
      old.seen = made.seen;
      old.pending = made.pending;
      old.surface = std::move(made.surface);
      old.vacant = false;
      m_runIndex[old.key] = h;
    }
    m_runs.resize(kept);
  }

  void LightGather::placeSpheres(std::span<const SphereLight> spheres) {
    m_sphereNew.clear();
    for (uint32_t i = 0; i < spheres.size(); ++i) {
      const auto found = m_sphereIndex.find(spheres[i].id);
      // (Two lights of one identity in a frame: the second is placed as a new one.)
      if (found == m_sphereIndex.end() || m_spherePlaces[found->second].seen == m_serial) {
        m_sphereNew.push_back(i);
        continue;
      }
      auto &place = m_spherePlaces[found->second];
      place.light = spheres[i];
      place.seen = m_serial;
    }
    for (const uint32_t i : m_sphereNew) {
      // The unlit place nearest to it (of equally near ones, the longest unlit).
      uint32_t free = ~0u;
      double nearest = 0;
      for (uint32_t k = 0; k < m_spherePlaces.size(); ++k) {
        const auto &place = m_spherePlaces[k];
        if (place.seen == m_serial)
          continue;
        double distance = 0;
        for (unsigned c = 0; c < 3; ++c) {
          const double d = double(place.light.position[c]) - spheres[i].position[c];
          distance += d * d;
        }
        if (free == ~0u || distance < nearest || (distance == nearest && place.seen < m_spherePlaces[free].seen)) {
          free = k;
          nearest = distance;
        }
      }
      if (free == ~0u) {
        free = uint32_t(m_spherePlaces.size());
        m_spherePlaces.resize(m_spherePlaces.size() + kSpherePlaces, SpherePlace{0, 0, spheres[i]});
      }
      auto &place = m_spherePlaces[free];
      if (const auto old = m_sphereIndex.find(place.id); old != m_sphereIndex.end() && old->second == free)
        m_sphereIndex.erase(old);
      place.id = spheres[i].id;
      place.seen = m_serial;
      place.light = spheres[i];
      // (The first of two with one identity keeps the index.)
      m_sphereIndex.try_emplace(place.id, free);
    }
  }

  void LightGather::forgetRuns() {
    m_runs.clear();
    m_runIndex.clear();
    m_oldestAbsent = m_oldestOtherAbsent = ~0ull;
    m_otherAbsent = m_absent = 0;
  }

  void LightGather::indexRuns() {
    m_runIndex.clear();
    for (uint32_t h = 0; h < m_runs.size(); ++h)
      if (!m_runs[h].vacant)
        m_runIndex.emplace(m_runs[h].key, h);
  }
} // namespace remix::scene
