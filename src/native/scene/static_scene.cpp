#include "scene/static_scene.h"
#include "platform/workers.h"
#include "scene/resources.h"
#include <remix/remix_native_ext.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <tuple>

namespace remix::scene {
  namespace {
    bool singularModel(const Matrix &m) {
      const float det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) +
                        m[8] * (m[1] * m[6] - m[5] * m[2]);
      return std::abs(det) < 1e-12f;
    }
    // Unit generations, unique in the process: a slot and its generation name
    // one build's surfaces and emitters even across static sets (the tracer's
    // light gather keeps a unit's emitters by them).
    uint64_t nextUnitGeneration() {
      static std::atomic<uint64_t> generations{0};
      return ++generations;
    }
  } // namespace

  uint32_t StaticScene::allocate() {
    if (!m_free.empty()) {
      const uint32_t slot = m_free.back();
      m_free.pop_back();
      return slot;
    }
    m_units.emplace_back();
    return uint32_t(m_units.size() - 1);
  }

  void StaticScene::removeUnit(uint32_t slot) {
    auto &unit = m_units[slot];
    if (!unit.live)
      return;
    if (auto found = m_keys.find({unit.id, unit.index}); found != m_keys.end()) {
      m_duplicates -= found->second > 1;
      if (!--found->second)
        m_keys.erase(found);
    }
    if (auto found = m_ids.find(unit.id); found != m_ids.end() && !--found->second)
      m_ids.erase(found);
    if (!unit.singular) {
      --m_tracedUnits;
      m_tracedSurfaces -= unit.surfaces.size();
    }
    m_liveSurfaces -= unit.surfaces.size();
    m_livePbr -= unit.pbrSurfaces;
    m_removed.push_back({slot, unit.id, unit.index});
    m_emittingDirty |= !unit.emitters.empty();
    ++m_statistics.removedUnits;
    m_dropped.push_back(m_removed.back());
    m_glows[slot] = 0;
    m_left.push_back(std::move(unit)); // sync() frees it, a part a frame
    unit = {};
    m_freeing.push_back(slot);
    m_orderDirty = true;
  }

  void StaticScene::remove(uint64_t handle) {
    const auto found = m_handles.find(handle);
    if (found == m_handles.end())
      return;
    for (const uint32_t slot : found->second)
      removeUnit(slot);
    m_handles.erase(found);
  }

  void StaticScene::build(const RetainedInstance &entry, SurfaceEmissionCache &emission,
                          const NativeResources *resources) {
    auto &slots = m_handles[entry.handle];
    const uint32_t count = entry.instanceCount();
    const uint32_t surfaces = entry.surfaceCount;
    while (slots.size() > count) {
      removeUnit(slots.back());
      slots.pop_back();
    }
    for (uint32_t i = 0; i < count; ++i) {
      const auto *records = entry.records.data() + size_t(i) * surfaces;
      bool reuse = i < slots.size();
      if (reuse) {
        const auto &existing = m_units[slots[i]];
        if (existing.id != records[0].instanceId || existing.index != records[0].instanceIndex) {
          removeUnit(slots[i]);
          slots[i] = allocate();
          reuse = false;
        }
      }
      const uint32_t slot = i < slots.size() ? slots[i] : allocate();
      if (i >= slots.size())
        slots.push_back(slot);
      auto &unit = m_units[slot];
      if (reuse) {
        // Rebuilt in place: the key is unchanged, so the order stays.
        if (!unit.singular) {
          --m_tracedUnits;
          m_tracedSurfaces -= unit.surfaces.size();
        }
        m_liveSurfaces -= unit.surfaces.size();
        m_livePbr -= unit.pbrSurfaces;
      } else {
        m_orderDirty = true;
        m_made.push_back(slot);
      }
      unit.handle = entry.handle;
      unit.id = records[0].instanceId;
      unit.index = records[0].instanceIndex;
      unit.generation = nextUnitGeneration();
      unit.live = true;
      unit.singular = singularModel(records[0].model);
      unit.surfaces.clear();
      unit.surfaces.reserve(surfaces);
      unit.pbrSurfaces = 0;
      m_emittingDirty |= !unit.emitters.empty();
      unit.emitters.clear();
      for (uint32_t s = 0; s < surfaces; ++s) {
        auto draw = records[s];
        if (resources)
          resources->applyDrawHidden(draw);
        TraceFrame::Surface surface{draw};
        // As prepareTraceFrame: paint only where blending is on.
        surface.draw.decal = draw.decal && draw.blend.enabled && !draw.material->transmission;
        const auto &material = *draw.material;
        // Eligible draws are not animated or scrolled: as at any time.
        surface.uv = surfaceTexcoord(surface.draw, 0.0, surface.animationFrame);
        unit.pbrSurfaces += material.pbr;
        unit.surfaces.push_back(std::move(surface));
        // Emitters, as prepareTraceFrame makes them (none for a singular unit).
        const auto &prepared = unit.surfaces.back();
        if (unit.singular || material.suppressEmissionLight || (draw.alphaOverride && draw.compare == 0) ||
            (material.emission[0] <= 0 && material.emission[1] <= 0 && material.emission[2] <= 0))
          continue;
        const auto reduction = emission.reduce(prepared.draw, prepared.uv);
        std::vector<SphereLight> lights;
        triangleEmitters(prepared.draw, *reduction, lights);
        for (size_t i = 0; i < lights.size(); ++i)
          // (A portal rim's lights are not its reduction's triangles: no layout.)
          unit.emitters.push_back(
              {lights[i], i < reduction->size() && !material.portalRim ? (*reduction)[i].layout : 0,
               bool(material.emissionTexture) && !material.portalRim});
      }
      m_emittingDirty |= !unit.emitters.empty();
      m_glows.resize(m_units.size());
      m_glows[slot] = !unit.emitters.empty();
      if (!unit.singular) {
        ++m_tracedUnits;
        m_tracedSurfaces += unit.surfaces.size();
      }
      m_liveSurfaces += unit.surfaces.size();
      m_livePbr += unit.pbrSurfaces;
      if (!reuse) {
        m_duplicates += m_keys[{unit.id, unit.index}]++ != 0;
        ++m_ids[unit.id];
      }
      if (!unit.pending) {
        unit.pending = true;
        m_rebuilt.push_back(slot);
      }
      m_partitionPending.push_back(slot);
      ++m_statistics.rebuiltUnits;
    }
    if (slots.empty())
      m_handles.erase(entry.handle);
  }

  bool StaticScene::sync(NativeResources &resources, OpacityCache &opacity, SurfaceEmissionCache &emission,
                         WorkerPool *workers) {
    if (!resources.staticDrawn())
      return false;
    const auto start = std::chrono::steady_clock::now();
    // What was removed before: thousands of small pieces of memory, freed over
    // some frames.
    m_left.erase(m_left.end() - std::min(m_left.size(), std::max<size_t>(512, m_left.size() / 16)), m_left.end());
    resources.takeStaticChanges(m_changes);
    m_statistics.changes += m_changes.size();
    if (resources.staticEpoch() != m_epoch) {
      // A new set (or a new consumer): rebuild every unit from the members.
      for (auto &[handle, slots] : m_handles)
        for (const uint32_t slot : slots)
          removeUnit(slot);
      m_handles.clear();
      m_epoch = resources.staticEpoch();
      resources.forEachStatic([&](const RetainedInstance &entry) { build(entry, emission, &resources); });
      ++m_statistics.resyncs;
    } else {
      for (const uint64_t handle : m_changes) {
        const auto *entry = resources.retained(handle);
        if (entry && entry->member)
          build(*entry, emission, &resources);
        else
          remove(handle);
      }
    }
    // Opacity partitions of the (re)built units: cached ones found on workers,
    // the rest proved serially, as prepareScene does for the frame's draws.
    if (!m_partitionPending.empty()) {
      std::sort(m_partitionPending.begin(), m_partitionPending.end());
      m_partitionPending.erase(std::unique(m_partitionPending.begin(), m_partitionPending.end()),
                               m_partitionPending.end());
      std::erase_if(m_partitionPending, [&](uint32_t slot) { return !m_units[slot].live; });
      auto find = [&](size_t i) {
        for (auto &surface : m_units[m_partitionPending[i]].surfaces)
          surface.opacity = opacity.find(surface.draw, surface.uv);
      };
      if (workers && m_partitionPending.size() > 64)
        workers->run(m_partitionPending.size(), find);
      else
        for (size_t i = 0; i < m_partitionPending.size(); ++i)
          find(i);
      for (const uint32_t slot : m_partitionPending)
        for (auto &surface : m_units[slot].surfaces)
          if (!surface.opacity)
            surface.opacity = opacity.partition(surface.draw, surface.uv);
      m_partitionPending.clear();
    }
    // Micromaps baked in the background since the last look
    // (OpacityCache::setAsyncMicromaps): units holding a pending partition
    // take its replacement and, when it brought a micromap, are built again so
    // their BLAS carries it.
    if (opacity.micromapInstallCount() != m_micromapInstalls) {
      m_micromapInstalls = opacity.micromapInstallCount();
      for (uint32_t slot = 0; slot < m_units.size(); ++slot) {
        auto &unit = m_units[slot];
        if (!unit.live)
          continue;
        bool rebuild = false;
        for (auto &surface : unit.surfaces)
          if (surface.opacity && surface.opacity->micromapPending) {
            // An evicted or abandoned entry is proved (and queued) again.
            auto current = opacity.find(surface.draw, surface.uv);
            if (!current)
              current = opacity.partition(surface.draw, surface.uv);
            if (current != surface.opacity) {
              rebuild |= current->micromap != nullptr;
              surface.opacity = std::move(current);
            }
          }
        if (!rebuild)
          continue;
        unit.generation = nextUnitGeneration();
        if (!unit.pending) {
          unit.pending = true;
          m_rebuilt.push_back(slot);
        }
        ++m_statistics.micromapUnits;
      }
    }
    if (m_orderDirty)
      sort();
    if (m_emittingDirty) {
      m_emitting.clear();
      for (const uint32_t slot : m_order)
        if (m_glows[slot])
          m_emitting.push_back(slot);
      m_emittingDirty = false;
    }
    m_statistics.units = m_tracedUnits;
    m_statistics.surfaces = m_tracedSurfaces;
    m_statistics.milliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return true;
  }

  void StaticScene::sort() {
    // Units keep their order: those gone are taken out and new ones put in, in
    // one pass over the slots and keys (not the units) from the first change.
    using Key = std::pair<uint64_t, uint32_t>;
    const auto keyOf = [&](uint32_t slot) { return Key{m_units[slot].id, m_units[slot].index}; };
    std::vector<size_t> gone;
    for (const auto &removed : m_dropped) {
      const auto range = std::equal_range(m_orderKeys.begin(), m_orderKeys.end(), Key{removed.id, removed.index});
      for (auto it = range.first; it != range.second; ++it)
        if (const size_t at = size_t(it - m_orderKeys.begin()); m_order[at] == removed.slot)
          gone.push_back(at);
    }
    std::sort(gone.begin(), gone.end());
    gone.erase(std::unique(gone.begin(), gone.end()), gone.end());
    std::erase_if(m_made, [&](uint32_t slot) { return !m_units[slot].live; });
    // (Those with one key by slot, as ever.)
    std::sort(m_made.begin(), m_made.end(), [&](uint32_t a, uint32_t b) {
      const Key x = keyOf(a), y = keyOf(b);
      return x != y ? x < y : a < b;
    });
    m_made.erase(std::unique(m_made.begin(), m_made.end()), m_made.end());
    size_t from = gone.empty() ? m_order.size() : gone[0];
    if (!m_made.empty())
      from = std::min(from, size_t(std::upper_bound(m_orderKeys.begin(), m_orderKeys.end(), keyOf(m_made[0])) -
                                   m_orderKeys.begin()));
    const std::vector<uint32_t> order(m_order.begin() + from, m_order.end());
    const std::vector<Key> keys(m_orderKeys.begin() + from, m_orderKeys.end());
    m_order.resize(from);
    m_orderKeys.resize(from);
    size_t made = 0, left = 0;
    const auto putBefore = [&](const Key *key) {
      for (; made < m_made.size() && (!key || keyOf(m_made[made]) < *key); ++made) {
        m_order.push_back(m_made[made]);
        m_orderKeys.push_back(keyOf(m_made[made]));
      }
    };
    for (size_t i = 0; i < order.size(); ++i) {
      if (left < gone.size() && gone[left] == from + i) {
        ++left;
        continue;
      }
      putBefore(&keys[i]);
      m_order.push_back(order[i]);
      m_orderKeys.push_back(keys[i]);
    }
    putBefore(nullptr);
    m_sortedEntries += m_order.size() - from;
    m_made.clear();
    m_dropped.clear();
    m_orderDirty = false;
    m_orderChanged = true;
  }

  void StaticScene::acknowledge() {
    for (const uint32_t slot : m_rebuilt)
      m_units[slot].pending = false;
    m_rebuilt.clear();
    m_removed.clear();
    m_free.insert(m_free.end(), m_freeing.begin(), m_freeing.end());
    m_freeing.clear();
    m_orderChanged = false;
  }

  void StaticScene::clear() {
    m_units.clear();
    m_left.clear();
    m_free.clear();
    m_freeing.clear();
    m_order.clear();
    m_orderKeys.clear();
    m_made.clear();
    m_dropped.clear();
    m_glows.clear();
    m_rebuilt.clear();
    m_removed.clear();
    m_handles.clear();
    m_keys.clear();
    m_ids.clear();
    m_epoch = ~0ull;
    m_duplicates = 0;
    m_tracedUnits = m_tracedSurfaces = m_liveSurfaces = m_livePbr = 0;
    m_orderChanged = m_orderDirty = m_emittingDirty = false;
    m_emitting.clear();
    m_partitionPending.clear();
    m_micromapInstalls = 0;
    m_timelines.clear();
    m_prunable.clear();
    m_absent.clear();
    m_committed = 0;
    m_hasCommitted = false;
  }

  void StaticScene::record(uint64_t id, uint32_t index, uint64_t serial, std::shared_ptr<const StaticUnitState> state) {
    auto &timeline = m_timelines[{id, index}];
    const bool unused = !state;
    if (!timeline.empty() && timeline.back().first == serial)
      timeline.back().second = std::move(state);
    else
      timeline.emplace_back(serial, std::move(state));
    if (timeline.size() > 1 || unused)
      m_prunable.emplace_back(id, index);
  }

  void StaticScene::absent(uint64_t serial) {
    if (m_absent.empty() || m_absent.back() < serial)
      m_absent.push_back(serial);
  }

  void StaticScene::prune(std::pair<uint64_t, uint32_t> k, std::vector<std::shared_ptr<const void>> *retired) {
    const auto found = m_timelines.find(k);
    if (found == m_timelines.end())
      return;
    auto &timeline = found->second;
    // Keep the state covering the committed frame and everything after it.
    size_t first = 0;
    while (first + 1 < timeline.size() && timeline[first + 1].first <= m_committed)
      ++first;
    if (first && retired)
      for (size_t i = 0; i < first; ++i)
        if (timeline[i].second)
          retired->push_back(timeline[i].second);
    timeline.erase(timeline.begin(), timeline.begin() + first);
    if (timeline.size() == 1 && !timeline[0].second && timeline[0].first <= m_committed)
      m_timelines.erase(found);
  }

  void StaticScene::committed(uint64_t serial, std::vector<std::shared_ptr<const void>> &retired) {
    m_committed = serial;
    m_hasCommitted = true;
    m_absent.erase(m_absent.begin(), std::lower_bound(m_absent.begin(), m_absent.end(), serial));
    std::sort(m_prunable.begin(), m_prunable.end());
    m_prunable.erase(std::unique(m_prunable.begin(), m_prunable.end()), m_prunable.end());
    size_t keep = 0;
    for (const auto &k : m_prunable) {
      prune(k, &retired);
      const auto found = m_timelines.find(k);
      if (found != m_timelines.end() && (found->second.size() > 1 || !found->second.back().second))
        m_prunable[keep++] = k;
    }
    m_prunable.resize(keep);
  }

  bool StaticScene::committedAbsent() const {
    return m_hasCommitted && std::binary_search(m_absent.begin(), m_absent.end(), m_committed);
  }

  const StaticUnitState *StaticScene::committedState(uint64_t id, uint32_t index) const {
    if (!m_hasCommitted || committedAbsent())
      return nullptr;
    const auto found = m_timelines.find({id, index});
    if (found == m_timelines.end())
      return nullptr;
    const StaticUnitState *state = nullptr;
    for (const auto &[serial, value] : found->second) {
      if (serial > m_committed)
        break;
      state = value.get();
    }
    return state;
  }

  const TemporalHistory::SurfaceHistory *StaticScene::previous(const TemporalKey &key) const {
    const auto *state = committedState(std::get<0>(key), std::get<1>(key));
    const uint32_t surface = std::get<2>(key);
    return state && surface < state->surfaces.size() ? &state->surfaces[surface] : nullptr;
  }

  uint64_t StaticScene::previousVertices(const TemporalKey &key) const {
    const auto *state = committedState(std::get<0>(key), std::get<1>(key));
    const uint32_t surface = std::get<2>(key);
    return state && surface < state->vertices.size() ? state->vertices[surface] : 0;
  }

  std::vector<TraceFrame::Emitter> mergedEmitters(const TraceFrame &frame, const StaticScene *statics,
                                                  bool filterEmission) {
    // The set's instances are all static; keys never collide.
    if (frame.staticUnits && statics && !statics->emitting().empty()) {
      std::vector<TraceFrame::Emitter> merged;
      const auto &emitting = statics->emitting();
      const auto &all = statics->units();
      auto unitEmitters = [&](const StaticUnit &unit) {
        for (auto emitter : unit.emitters) {
          emitter.animated = filterEmission && emitter.animated;
          if (!emitter.animated)
            emitter.layout = 0;
          merged.push_back(emitter);
        }
      };
      size_t next = 0;
      for (size_t i = 0; i < frame.instances.size(); ++i) {
        const auto &draw = frame.instances[i][0].draw;
        for (; next < emitting.size(); ++next) {
          const auto &unit = all[emitting[next]];
          if (std::tie(draw.classification, draw.instanceId, draw.instanceIndex) <
              std::make_tuple(uint32_t(REMIXAPI_INSTANCE_STATIC_EXT), unit.id, unit.index))
            break;
          unitEmitters(unit);
        }
        const auto own = frame.flatEmitters(frame.emitterFirst[i], frame.emitterFirst[i + 1]);
        merged.insert(merged.end(), own.begin(), own.end());
      }
      for (; next < emitting.size(); ++next)
        unitEmitters(all[emitting[next]]);
      return merged;
    }
    return frame.flatEmitters();
  }

  TraceFrame prepareSceneFrame(NativeResources &resources, StaticScene *statics, OpacityCache &opacity,
                               WorkerPool *workers, bool opacityProfile, double seconds, bool filterEmission,
                               SurfaceEmissionCache &emissionCache) {
    using Clock = std::chrono::steady_clock;
    auto &costs = g_frameCosts;
    const bool timed = sceneTimings();
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
      return std::chrono::duration<double, std::milli>(b - a).count();
    };
    const auto now = [&] { return timed ? Clock::now() : Clock::time_point{}; };
    const auto began = now();
    const double before[8] = {costs.sync,   costs.local,    costs.ids,  costs.instances,
                              costs.sort,   costs.emitters, costs.find, costs.partition};
    bool units = statics && !opacityProfile && statics->sync(resources, opacity, emissionCache, workers);
    const auto synced = now();
    costs.sync += ms(began, synced);
    if (units) {
      // Frame-local static instances would interleave with the set, and
      // colliding set keys make prepareTraceFrame reject the frame: trace
      // such a frame from the full draw list, exactly as without the set.
      bool local = statics->duplicates();
      for (const auto &draw : resources.draws())
        local |= draw.traced() && draw.classification == REMIXAPI_INSTANCE_STATIC_EXT;
      units = !local;
    }
    if (!units)
      resources.expandStatic();
    costs.local += ms(synced, now());
    auto frame =
        prepareTraceFrame(resources.draws(), seconds, filterEmission, emissionCache, units ? statics : nullptr);
    frame.staticUnits = units;
    // Coverage proof is CPU-only and can overlap the previous GPU submission.
    // Keep the result on this immutable frame, alongside its animated UVs.
    // Cached partitions are found on workers; the rest (new, revalidated or
    // replaced entries) go through partition() in draw order, as before. The
    // profile's lookup and hit counters need every lookup in partition().
    const auto found = now();
    if (!opacityProfile && workers) {
      constexpr size_t instancesPerTask = 512;
      const size_t count = frame.instances.size();
      workers->run((count + instancesPerTask - 1) / instancesPerTask, [&](size_t task) {
        for (size_t i = task * instancesPerTask; i < std::min(count, (task + 1) * instancesPerTask); ++i)
          for (auto &surface : frame.instances[i])
            surface.opacity = opacity.find(surface.draw, surface.uv);
      });
    }
    const auto partitioned = now();
    costs.find += ms(found, partitioned);
    for (auto instance : frame.instances)
      for (auto &surface : instance)
        if (!surface.opacity)
          surface.opacity = opacity.partition(surface.draw, surface.uv);
    costs.partition += ms(partitioned, now());
    if (timed) {
      const double after[8] = {costs.sync,   costs.local,    costs.ids,  costs.instances,
                               costs.sort,   costs.emitters, costs.find, costs.partition};
      double total = 0;
      for (unsigned i = 0; i < 8; ++i)
        total += after[i] - before[i];
      if (total > costs.slowestTotal) {
        costs.slowestTotal = total;
        for (unsigned i = 0; i < 8; ++i)
          costs.slowest[i] = after[i] - before[i];
      }
    }
    ++costs.frames;
    return frame;
  }
} // namespace remix::scene
