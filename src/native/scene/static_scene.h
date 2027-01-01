#pragma once
#include "scene/emission.h"
#include "scene/flat_map.h"
#include "scene/opacity.h"
#include "scene/temporal.h"
#include "scene/trace_frame.h"
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace remix {
  class NativeResources;
  class WorkerPool;
} // namespace remix

namespace remix::scene {
  // One traced instance of the persistent static set: a retained handle's GPU
  // instance, with its surfaces prepared exactly as prepareTraceFrame would
  // prepare its draws (decal state, UVs, opacity partitions). Units live in
  // stable slots; a slot is reused only after the tracer acknowledged its
  // removal. A unit whose instance is hidden stays as it is, marked hidden
  // (StaticScene::hidden): it is not traced, does not light and is not
  // counted, and comes back by losing the mark.
  struct StaticUnit {
    uint64_t handle = 0, id = 0;
    uint32_t index = 0;                        // instanceIndex
    uint64_t generation = 0;                   // changes whenever the unit is (re)built; unique in the process
    bool live = false;                         // the slot holds a unit
    bool singular = false;                     // dropped from tracing, as prepareTraceFrame drops it
    bool pending = false;                      // listed in rebuilt()
    uint32_t pbrSurfaces = 0;                  // surfaces with a PBR material
    std::vector<TraceFrame::Surface> surfaces; // mesh surface order
    // Its emissive triangles, as prepareTraceFrame emits them; animated says
    // whether the surface has an emission texture (animated when filtering).
    std::vector<TraceFrame::Emitter> emitters;
  };

  // What one unit was in one prepared frame, for temporal history: the draws
  // TemporalHistory would have staged and the vertex buffers the tracer would
  // have kept as previous vertices.
  struct StaticUnitState {
    std::vector<TemporalHistory::SurfaceHistory> surfaces; // by surface index
    std::vector<std::shared_ptr<const void>> owners;       // keep the vertex buffers alive
    std::vector<uint64_t> vertices;                        // their addresses, by surface index
  };

  // The tracer's copy of the persistent static set (NativeResources::
  // setPersistentStatic), updated from the handles that changed. Also the
  // temporal history of the set: units are not staged into TemporalHistory
  // every frame; instead each unit's state is recorded when it changes, and
  // looked up for the last committed frame.
  class StaticScene : public TemporalHistory::Fallback {
  public:
    struct Statistics {
      uint64_t units = 0, surfaces = 0, rebuiltUnits = 0, removedUnits = 0, changes = 0, resyncs = 0;
      uint64_t hiddenUnits = 0;   // kept without being traced
      uint64_t toggledUnits = 0;  // hidden or shown, with nothing made again
      uint64_t micromapUnits = 0; // rebuilt for a micromap baked in the background
      double milliseconds = 0; // sync()
    };
    // Brings the units up to date with resources' static set. False when this
    // frame's set is not drawn through the table; the units are then unused.
    bool sync(NativeResources &resources, OpacityCache &opacity, SurfaceEmissionCache &emission, WorkerPool *workers);
    const std::vector<StaticUnit> &units() const { return m_units; }
    // Live units in trace order ((instanceId, instanceIndex) ascending), hidden
    // ones included.
    const std::vector<uint32_t> &order() const { return m_order; }
    bool hidden(uint32_t slot) const { return m_slots[slot].hidden != 0; }
    // Shown units with emitters, in trace order.
    const std::vector<uint32_t> &emitting() const { return m_emitting; }
    // Since the last acknowledge(): units built or rebuilt, units removed
    // (their slots and keys), and whether order() changed.
    const std::vector<uint32_t> &rebuilt() const { return m_rebuilt; }
    struct Removed {
      uint32_t slot;
      uint64_t id;
      uint32_t index;
    };
    const std::vector<Removed> &removed() const { return m_removed; }
    bool orderChanged() const { return m_orderChanged; }
    // Also since then: slots whose unit was hidden or shown, each once (it may
    // be as it was, or gone).
    const std::vector<uint32_t> &toggled() const { return m_toggled; }
    // serial: of the frame that took them (record()).
    void acknowledge(uint64_t serial);
    // Keys of live units, for prepareTraceFrame's identity rules (hasId: of
    // hidden ones too).
    bool hasId(uint64_t id) const { return m_ids.count(id) != 0; }
    bool contains(uint64_t id, uint32_t index) const {
      const auto found = m_keys.find({id, index});
      if (found == m_keys.end())
        return false;
      if (!hidden(found->second.slot))
        return true;
      m_claimed.push_back(m_units[found->second.slot].handle);
      return false;
    }
    // Gives up the hidden units whose keys contains() was asked for: they are
    // an instance's of the frame.
    void giveUpClaimed();
    // Gives up all hidden ones: a frame traced without the set may have an
    // instance of its own under any of their keys.
    void giveUpHidden();
    bool duplicates() const { return m_duplicates != 0; }
    // Live, shown, non-singular units and their surfaces.
    size_t tracedUnits() const { return m_tracedUnits; }
    size_t tracedSurfaces() const { return m_tracedSurfaces; }
    // Surfaces of all shown units (singular ones included, as the frame's
    // draw list includes them), with and without a PBR material.
    size_t liveSurfaces() const { return m_liveSurfaces; }
    size_t livePbrSurfaces() const { return m_livePbr; }
    // Entries of the order gone through for what was made and removed.
    uint64_t sortedEntries() const { return m_sortedEntries; }
    // Forget everything (tracer reset); the next sync rebuilds all units.
    void clear();
    // The next sync rebuilds every unit, as for a new set, keeping history:
    // their opacity partitions depend on a changed OpacityCache setting.
    void invalidate() { m_epoch = ~0ull; }
    const Statistics &statistics() const { return m_statistics; }
    void resetStatistics() { m_statistics = {}; }

    // History. serial numbers prepared frames. record(): the unit (id, index)
    // was traced with state in frame serial (null: not traced). absent(): no
    // unit took part in frame serial. committed(): frame serial became the
    // committed history; states no lookup can reach any more go to retired.
    void record(uint64_t id, uint32_t index, uint64_t serial, std::shared_ptr<const StaticUnitState> state);
    void absent(uint64_t serial);
    void committed(uint64_t serial, std::vector<std::shared_ptr<const void>> &retired);
    // The unit's state in the committed frame, or null.
    const StaticUnitState *committedState(uint64_t id, uint32_t index) const;
    const TemporalHistory::SurfaceHistory *previous(const TemporalKey &key) const override;
    // Previous vertex buffer address of key, or 0.
    uint64_t previousVertices(const TemporalKey &key) const;
    bool hasCommitted() const { return m_hasCommitted; }
    uint64_t committedSerial() const { return m_committed; }
    // The committed frame was traced without the set (absent()).
    bool committedAbsent() const;

  private:
    static uint64_t key(uint64_t id, uint32_t index) {
      uint64_t h = id ^ (uint64_t(index) + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
      return h ^ (h >> 31);
    }
    struct KeyHash {
      size_t operator()(const std::pair<uint64_t, uint32_t> &k) const { return size_t(key(k.first, k.second)); }
    };
    void build(const struct RetainedInstance &entry, SurfaceEmissionCache &emission,
               const class NativeResources *resources = nullptr);
    // Beside m_units, all that hiding or showing one needs.
    struct Slot {
      uint32_t surfaces = 0, pbr = 0;
      uint32_t next = none; // the handle's next unit
      uint8_t singular = 0, glows = 0, toggled = 0;
      uint8_t hidden = 0;
      // The first frame without it, and the first with it again; 0: none (acknowledge).
      uint64_t hiddenAt = 0, shownAt = 0;
    };
    static constexpr uint32_t none = ~0u;
    struct Held {
      uint64_t revision = 0; // of the records its units were made from
      uint32_t first = none; // unit by index: Slot::next
      bool hidden = false;
    };
    struct Holder {
      uint32_t count = 0;   // units with this key
      uint32_t slot = none; // one of them; a hidden one is the only one
    };
    void apply(const struct RetainedInstance &entry, SurfaceEmissionCache &emission,
               const class NativeResources &resources);
    void show(Held &held, bool visible);
    void count(uint32_t slot, bool in); // into the sums, or out of them
    void toggle(uint32_t slot);
    void remove(uint64_t handle);
    void removeUnit(uint32_t slot);
    void endPast(uint32_t slot);
    uint32_t allocate();
    void sort();
    void prune(std::pair<uint64_t, uint32_t> key, std::vector<std::shared_ptr<const void>> *retired);

    std::vector<StaticUnit> m_units;
    std::vector<StaticUnit> m_left; // removed ones, whose memory is still to be freed
    std::vector<uint32_t> m_free, m_freeing, m_order, m_rebuilt, m_emitting;
    std::vector<Removed> m_removed;
    // Beside m_order: the units' keys. And what sort() has to put right in
    // both: units made and removed since.
    std::vector<std::pair<uint64_t, uint32_t>> m_orderKeys;
    std::vector<uint32_t> m_made;
    std::vector<Removed> m_dropped;
    std::vector<Slot> m_slots; // by slot, as m_units
    std::vector<uint32_t> m_toggled, m_unitsOf;
    size_t m_hiddenUnits = 0;
    FlatMap<Held> m_handles;
    std::unordered_map<std::pair<uint64_t, uint32_t>, Holder, KeyHash> m_keys;   // (id, index)
    std::unordered_map<uint64_t, uint32_t> m_ids;                                // id -> unit count
    uint64_t m_epoch = ~0ull;
    uint32_t m_duplicates = 0;
    size_t m_tracedUnits = 0, m_tracedSurfaces = 0, m_liveSurfaces = 0, m_livePbr = 0;
    bool m_orderChanged = false, m_orderDirty = false, m_emittingDirty = false;
    std::vector<uint64_t> m_changes;
    std::vector<const struct RetainedInstance *> m_shown; // scratch
    mutable std::vector<uint64_t> m_claimed;              // handles
    uint64_t m_sortedEntries = 0;
    std::vector<uint32_t> m_partitionPending;
    uint64_t m_micromapInstalls = 0; // OpacityCache::micromapInstallCount() last seen
    Statistics m_statistics;

    using Timeline = std::vector<std::pair<uint64_t, std::shared_ptr<const StaticUnitState>>>;
    std::unordered_map<std::pair<uint64_t, uint32_t>, Timeline, KeyHash> m_timelines;
    std::vector<std::pair<uint64_t, uint32_t>> m_prunable; // timelines with more than one state, or ending unused
    std::vector<uint64_t> m_absent;                        // ascending serials
    uint64_t m_committed = 0;
    bool m_hasCommitted = false;
  };

  // The CPU half of PathTracer::prepareScene. With statics, the static set
  // drawn this frame (NativeResources::staticDrawn) stays in statics and
  // frame.staticUnits is set; otherwise, and whenever the frame could not be
  // traced exactly that way (frame-local static instances, the opacity
  // profile), the set is expanded into the draw list and traced as before.
  TraceFrame prepareSceneFrame(NativeResources &resources, StaticScene *statics, OpacityCache &opacity,
                               WorkerPool *workers, bool opacityProfile, double seconds, bool filterEmission,
                               SurfaceEmissionCache &emissionCache);
  // A frame's emitters in trace order: with frame.staticUnits, the set's
  // (StaticScene::emitting) merged with the frame's own, which are all that
  // frame.emitters holds; otherwise frame.emitters. PathTracer::prepareScene
  // reads the two lists where they are (the light tree orders its input):
  // merging copied every static emitter each frame.
  std::vector<TraceFrame::Emitter> mergedEmitters(const TraceFrame &frame, const StaticScene *statics,
                                                  bool filterEmission);
} // namespace remix::scene
