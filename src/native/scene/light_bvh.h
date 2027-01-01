#pragma once
#include <cstdlib>
#include "scene/types.h"
#include <array>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace remix::scene {
  // std430 records shared with light_bvh.glsl. Analytic emitters need no
  // geometry.
  struct LightEmitter {
    float positionRadius[4] = {};
    float radiance[4] = {};
    float corners[3][4] = {};
    float directionCone[4] = {}, shaping[4] = {};
  };
  struct LightNode {
    float minimumPower[4] = {};
    float maximum[4] = {}; // xyz bounds; w largest emitter radius squared
    // Internal: left, right, first leaf rank, leaf count. Leaf: leaf rank,
    // emitter count, first emitter, 1. A leaf's emitters are consecutive;
    // LightEmitter::shaping[2] holds the running share of the leaf's power
    // up to and including each, shaping[3] its own share (the shader picks
    // one by it: light_bvh.glsl leafEmitter).
    uint32_t links[4] = {};
    // Conty & Kulla (2018) orientation bounding cone: unit axis and packed
    // snorm16x2 (cos(theta_o), cos(theta_e)) rounded down so the angular bound
    // is conservative; 0x80018001u (-1, -1) marks omnidirectional emission.
    float coneAxis[3] = {0.f, 0.f, 1.f};
    uint32_t coneAngles = 0x80018001u;
  };
  static_assert(sizeof(LightEmitter) == 112 && sizeof(LightNode) == 64);
  // Dev aid (lighttree.request, api/lifecycle.cpp): the renderer saves its
  // next combined light tree to this path (LightBvh::save) and clears it.
  inline std::mutex g_lightTreeSaveMutex;
  inline std::string g_lightTreeSavePath;
  // A sphere light that moved, reshaped, changed power or switched on/off since
  // the previous update: its emitter now and before (zero radiance when absent).
  struct MovedLight {
    LightEmitter current, previous;
  };
  // The hierarchy has two parts. The static part holds the lights that were
  // present and at rest when it was built; its emitter and node indices stay
  // put until the next build (a light that leaves keeps its slot, unlit, and
  // returns to it). Lights that appear afterwards, and the emitters of
  // instances the host declared dynamic, form the dynamic part: a subtree of
  // its own behind the static nodes and emitters, rebuilt whenever its
  // membership changes (the units that stay keep their subtrees). Only a
  // build changes static indices, so only a build
  // invalidates what refers to them (visibility table, guiding history).
  // Without dynamic lights the hierarchy is the static part alone. Leaves are
  // runs of at most clusterSize() emitters of one surface draw
  // (SphereLight::group), in their spatial order; sphere lights and other
  // groups of one are leaves of their own. A build
  // keeps the slots of lights that were present within kRetain updates, so
  // lights that leave the host's view for a while (out of its culling) return
  // to their slots instead of to the dynamic part; a rebuild of the dynamic
  // part keeps those absent under kRebuildRetain updates.
  // REMIX_SCENE_TIMINGS=1: time scene preparation's steps (LightChurn::phases,
  // FrameCosts) for the timings dump; off, those clocks are not read.
  inline bool sceneTimings() {
    static const bool enabled = [] {
      const char *value = std::getenv("REMIX_SCENE_TIMINGS");
      return value && value[0] && value[0] != '0';
    }();
    return enabled;
  }

  // Dynamic part rebuilds of all trees since this was last read
  // (diagnostics): lights that appeared (and their surfaces) and slots of
  // lights gone that were dropped.
  struct LightChurn {
    uint64_t rebuilds = 0, added = 0, removed = 0, addedSurfaces = 0;
    uint32_t unlit = 0; // the last update's unlit dynamic slots
    // Time by phase of update (ms, REMIX_SCENE_TIMINGS): order, copy, moved+compare, static
    // match, dynamic merge, slot writes, bounds, builds, counts, significance.
    double phases[10] = {};
    // Updates that appended lights: the lights there before, the merge, the
    // dynamic part's clusters, its nodes, its bounds, the rest. Milliseconds.
    double append[6] = {};
    uint64_t appends = 0;
    uint64_t updates = 0, snapshots = 0; // significance snapshots taken
  };
  inline LightChurn g_lightChurn;

  class LightBvh {
  public:
    LightBvh() : m_instance(nextInstance()) {}
    // What the caller knows changed in an update's input (PathTracer's
    // gather): the input has the size of the one numbered `previous` and,
    // outside `ranges` ([first, end) input indices, ascending), the same lights
    // in the same places. Then only those lights are compared, written and
    // refitted, instead of all of them (most of a level's emitters are at rest
    // while a few lights move). A hint relative to another input than this
    // hierarchy's last one is ignored, as is one whose changed lights differ
    // in identity, type, surface, rank or dynamic flag, and one due a rebuild:
    // those updates compare everything. Either way the result is the same.
    struct InputChanges {
      uint64_t serial = 0, previous = 0; // this input's number, and the one it is relative to
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
      // Lights at the end of this input that `previous` did not have (the
      // ranges are of the lights before them, which keep their places): the
      // emitters of surfaces drawn for the first time. They join the
      // dynamic part, which alone is built again (appendDynamic).
      uint32_t appended = 0;
    };
    bool update(std::span<const SphereLight> lights, const InputChanges *changes);
    bool update(const std::vector<SphereLight> &lights, const InputChanges *changes = nullptr) {
      return update(std::span<const SphereLight>(lights), changes);
    }
    // Upload deltas. A GPU copy made at `generation` of this hierarchy (by
    // instance()) is brought up to date by copying only the emitters and
    // nodes changed since, as [first, end) ranges (nearby ones merged):
    // refits mark what bounds() rewrote. False when it must be copied whole
    // (built since, or another hierarchy's copy). Props flickering in and out
    // of view changed a few thousand of ~100k emitters a frame while all
    // 12 MB were copied, ~4 ms over a Thunderbolt eGPU's PCIe link.
    using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
    bool changedSince(uint64_t instance, uint64_t generation, Ranges &emitters, Ranges &nodes) const;
    uint64_t instance() const { return m_instance; }
    // While on, updates put off the builds that only tidy the hierarchy
    // (lights at rest into the static part, slots of lights long gone); it is
    // right without them, and LightTreeBuilds makes them on another thread.
    void deferBuilds(bool defer) { m_deferBuilds = defer; }
    // Such a build is wanted by the next update.
    bool buildDue() const { return !m_nodes.empty() && m_update + 1 >= std::min(m_due, m_nextStale); }
    // Emitters a leaf holds at most (1: a leaf per emitter). A change makes
    // the next update build the hierarchy anew.
    void setClusterSize(uint32_t size);
    // Halves of at least this many leaves are built at the same time (the
    // same nodes in the same places as one after the other; ~0u: never).
    void setForkLeaves(uint32_t leaves) { m_forkLeaves = leaves; }
    uint32_t clusterSize() const { return m_clusterSize; }
    // Selection weights are power to this exponent (1: power). A change
    // makes the next update build anew.
    void setPowerExponent(float exponent);
    // The leaves of the build before the last one, by node index, to the
    // leaf now holding their first light (new index + 1; 0: gone), when the
    // last build followed `builds` == fromBuilds: what refers to leaves (the
    // light guide) carries over the rebuild. Null otherwise.
    const std::vector<uint32_t> *leafRemap(uint64_t fromBuilds) const {
      return fromBuilds + 1 == builds && !m_leafRemap.empty() ? &m_leafRemap : nullptr;
    }
    uint32_t leafCount() const { return uint32_t(m_clusters.size()); }
    const std::vector<LightEmitter> &emitters() const { return m_emitters; }
    const std::vector<LightNode> &nodes() const { return m_nodes; }
    // The node and emitter counts (two uint32), then the nodes and emitters
    // as uploaded, for offline analysis of selection probabilities.
    bool save(const char *path) const;
    // The lights in emitter order: static slots (by type and identity, as
    // built; unlit when the light is gone), then the dynamic lights.
    const std::vector<SphereLight> &lights() const { return m_lights; }
    // Lights that changed in the last update (at most kMaxMoved; the denoiser's
    // local history confidence). Empty when nothing changed.
    static constexpr size_t kMaxMoved = 16;
    const std::vector<MovedLight> &moved() const { return m_moved; }
    // builds: the whole hierarchy (static indices changed). refits: updates
    // that kept them. dynamicBuilds: refits that rebuilt the dynamic part.
    uint64_t generation = 0, builds = 0, refits = 0, dynamicBuilds = 0;
    uint64_t changedOnly = 0; // updates that read only the changes they were told of (InputChanges)
    uint64_t appendedOnly = 0; // of them, those that also took appended lights (InputChanges::appended)
    uint64_t sorts = 0; // updates whose input came in a new order
    enum Reason : uint32_t { None, Initial, FirstDynamic, Settled, Retired, Cleared, ReasonCount };
    uint64_t buildReasons[ReasonCount] = {};
    uint32_t lastBuildReason = None;
    // Static slots in use, dynamic lights present, static slots whose light is gone,
    // and lights of host-declared dynamic instances.
    uint32_t staticLights = 0, dynamicLights = 0, retiredSlots = 0, instanceLights = 0;
    uint32_t unlitDynamicSlots = 0; // dynamic slots whose light is gone (kept kRetain updates)
    // Emitters [0, staticEmitters()) and nodes [0, staticNodes()) belong to
    // the static part (with the root and the dynamic part's root).
    uint32_t staticEmitters() const { return m_staticCount; }
    uint32_t staticNodes() const { return m_staticNodes; }
    // Separate transport updates, scene-wide temporal response and the spatial
    // correspondence used by visibility guidance. Color animation changes only
    // transport unless its aggregate power change is significant.
    uint64_t lightingGeneration = 0, visibilityGeneration = 0;
    uint32_t active = 0, depth = 0;
    double updateMilliseconds = 0;
    // The last build (builds), and all of them.
    double buildMilliseconds = 0, buildTotalMilliseconds = 0;
    // Same bounded-distance importance estimate as the shader; useful for PDF
    // validation.
    static double weight(const LightNode &node, const float position[3], const float normal[3], double range = 0);
    static double falloff(double distanceSquared, double range);
    // Updates a new light stays in the dynamic part before it counts as at
    // rest, and between builds.
    static constexpr uint64_t kSettle = 60, kBuildInterval = 120;
    // Updates an absent light keeps its static slot through builds (unless
    // nearly all of the static part is absent: a level that was left), and its
    // dynamic one while the dynamic part's lights stay the same.
    static constexpr uint64_t kRetain = 1800;
    // Updates an absent light keeps its dynamic slot through a rebuild of
    // the dynamic part (one another light's arrival forces).
    static constexpr uint64_t kRebuildRetain = 8;
    // A build for lights that came to rest takes the whole hierarchy, so the
    // lights waiting must be at least one in kSettleShare of its emitters:
    // fewer stay in the dynamic part, where they cost nothing. (Two lights
    // going between rest and motion rebuilt 125,000 every few seconds, 65 ms
    // each time.) A hierarchy of at most kSmallBuild emitters is always built:
    // its build is cheap.
    static constexpr uint32_t kSettleShare = 64, kSmallBuild = 4096;
    // The static part is grouped by where its lights were when it was built.
    // Once one in kDisplacedShare of its lit sphere lights (at least two; in
    // a hierarchy of at most kSmallBuild emitters, one) rests elsewhere it is
    // built again: another level's lights take the places of the last one's
    // (LightGather::SpherePlace), and refits of the old groups gave boxes
    // over the whole level, all alike to a receiver. Every map light then
    // flickered, its light sampled with some 60 times the variance.
    static constexpr uint32_t kDisplacedShare = 8;

    // Updates between groupings of the dynamic part's units anew when lights of
    // it moved and none arrived (an arrival groups them): the tree over them
    // is by where they were. One in kRegroupShare of its lights when more.
    static constexpr uint64_t kRegroup = 64, kRegroupShare = 64;
    // Absent dynamic lights go at once when they are more than this and than
    // the input (all of a level's glowing surfaces switched off).
    static constexpr uint32_t kCrowded = 1024;

  private:
    std::vector<MovedLight> m_moved;
    std::vector<std::tuple<uint32_t, uint64_t, uint32_t, uint64_t>> m_movedKeys;
    void tagMovedLeaves();
    // staticSeen: the update each static light was last present in (absent
    // ones keep their slot, unlit).
    void build(std::vector<SphereLight> statics, std::vector<uint64_t> staticStamps, std::vector<uint64_t> staticSeen,
               std::vector<SphereLight> dynamics, std::vector<uint64_t> dynamicStamps,
               std::vector<uint64_t> dynamicSeen, Reason reason);
    // structure: the whole hierarchy counts as rewritten (changedSince); else
    // only what bounds() writes, the dynamic part's nodes and emitters.
    // origin: per dynamic light now, the dynamic slot it had before (~0u:
    // none), when the caller knows; a unit whose lights all kept theirs then
    // keeps its subtree. carry: those lights are as they were too, so their
    // emitters and bounds are kept as well.
    void buildDynamic(bool structure = true, std::span<const uint32_t> origin = {}, bool carry = false);
    // The dynamic part is a tree of units, each a subtree of its own: the
    // emitters of one surface draw (a prop's emissive triangles), or a light
    // without a group. A unit's subtree is built when it appears and moved
    // as it is when the part is rebuilt for another's arrival (a prop's
    // triangles stay as they are to each other, and refits keep its bounds):
    // a rebuild over every dynamic leaf took 8 ms with 95,000 dynamic
    // emitters, each time one more panel came into view. In emitter order.
    void regroup();              // when due: see kRegroup
    bool m_dynamicMoved = false; // since the units were last grouped
    uint64_t m_groupedAt = 0;
    struct Unit {
      uint32_t triangle = 0;
      uint64_t group = 0;
      uint32_t firstEmitter = 0, emitters = 0;
      // Its root, the first of the nodes below it (consecutive), its first
      // leaf rank and its levels below the root.
      uint32_t root = 0, next = 0, rank = 0, depth = 0;
    };
    std::vector<Unit> m_units;
    std::vector<LightEmitter> m_emitterScratch;
    struct DynamicBuild;
    // Units, emitters, leaves and nodes of the dynamic part, from m_lights.
    void buildDynamicPart(std::span<const uint32_t> origin, bool carry);
    uint32_t buildUnits(uint32_t index, DynamicBuild &build, uint32_t begin, uint32_t end, uint32_t level,
                        uint32_t next, uint32_t rank);
    template <class ExtentOf>
    uint32_t splitRange(std::vector<uint32_t> &order, uint32_t begin, uint32_t end, uint32_t level,
                        const std::vector<std::array<float, 3>> &centers, const std::vector<float> &coneAngles,
                        ExtentOf &&extentOf) const;
    // Leaves over the emitters [begin, end) (m_clusters, m_centers).
    void makeClusters(uint32_t begin, uint32_t end);
    // A subtree over the leaves order[begin, end).
    void buildInto(uint32_t index, std::vector<uint32_t> &order, uint32_t begin, uint32_t end, uint32_t level);
    uint32_t buildNodes(uint32_t index, std::vector<uint32_t> &order, uint32_t begin, uint32_t end, uint32_t level,
                        uint32_t next);
    void bounds(uint32_t index);
    void significance(const std::vector<SphereLight> &sorted);
    // An update of only the input ranges `changes` names (update's
    // InputChanges): false, having changed nothing, when it does not apply
    // and everything must be compared. `result` is update's.
    bool updateChanged(std::span<const SphereLight> input, const InputChanges &changes, bool &result);
    // updateChanged for the lights that were there, then the appended ones
    // into the dynamic part: what a light arriving cost before was a pass
    // over every light of the level for each of the update's steps and the
    // whole hierarchy uploaded again, 20 ms with 125,000 emitters, each time
    // a prop with emissive triangles came into view. The sorted input then
    // ends with the appended lights, in their own key order, until the next
    // update that compares everything sorts it again (m_orderAppended).
    bool appendDynamic(std::span<const SphereLight> input, const InputChanges &changes, bool &result);
    // The snapshot is replaced once the change outweighs a quarter of the light.
    void snapshotIfChanged();
    void snapshot();
    uint32_t m_forkLeaves = 96;
    double m_clusterMilliseconds = 0; // of the last buildDynamic: makeClusters
    // After an update that compared everything: which slot holds each sorted
    // input light (m_slotOf), which dynamic slots have one, and the absent
    // static slots' retirement.
    void mapSlots();
    // waiting: the lights at rest or coming to it in the dynamic part (not
    // those of dynamic instances); settled: those of them at rest.
    uint64_t due(uint64_t oldest, uint64_t newest, uint32_t stale, uint32_t waiting, uint32_t settled) const;
    // The update a build is due in for the static sphere lights elsewhere
    // than the last one had them (kDisplacedShare). input: also with the lights
    // m_changed names there, not yet in their slots (updateChanged).
    uint64_t displacedDue(std::span<const SphereLight> input = {});
    std::vector<std::array<float, 3>> m_builtAtPosition; // per static sphere light's slot
    std::vector<uint64_t> m_displaced; // its scratch: when those lights last moved
    // m_order by (type, identity) of the input; radix sort on these.
    void sortOrder(std::span<const SphereLight> lights);
    std::vector<std::pair<uint64_t, uint32_t>> m_sortKeys, m_sortSpare;
    struct SortRun {
      uint32_t triangle;
      uint64_t group, id; // id: of a light without a group (each its own run)
      uint32_t first, count;
    };
    std::vector<SortRun> m_runs;
    // Per leaf: first emitter and count, center and static cone span of its emitters.
    std::vector<std::pair<uint32_t, uint32_t>> m_clusters;
    std::vector<std::array<float, 3>> m_centers;
    std::vector<float> m_coneAngles;
    uint32_t m_clusterSize = 1, m_staticClusters = 0;
    float m_powerExponent = 1;
    std::vector<uint32_t> m_leafRemap;
    // Input identity order survives radiance animation.
    std::vector<std::pair<uint64_t, uint32_t>> m_sourceKeys;
    bool m_orderAppended = false; // m_order and m_sorted are not in key order throughout (appendDynamic)
    std::vector<uint32_t> m_order, m_parents, m_leaves;
    std::vector<uint8_t> m_dirty;
    std::vector<SphereLight> m_sorted; // the last input, by type and identity
    std::vector<SphereLight> m_input;  // this update's input in that order (storage kept)
    std::vector<SphereLight> m_lights; // per emitter
    std::vector<SphereLight> m_temporalLights;
    std::vector<double> m_temporalEnergies, m_energyScratch; // per snapshot light; scratch
    std::vector<LightEmitter> m_emitters;
    std::vector<LightNode> m_nodes;
    // Per emitter: the update its geometry last changed in (or it appeared).
    std::vector<uint64_t> m_stamps;
    std::vector<uint8_t> m_present; // per static slot: its light is submitted
    std::vector<uint64_t> m_seen;   // per static slot: the update it was last submitted in
    // Per emitter and node: the generation that last rewrote it (refits);
    // m_structure: the generation of the last build (all rewritten).
    std::vector<uint64_t> m_emitterChanged, m_nodeChanged;
    uint64_t m_structure = 0, m_changing = 0; // m_changing: this update's generation
    uint64_t m_instance = 0;
    static uint64_t nextInstance() {
      static std::atomic<uint64_t> next{1};
      return next++;
    }
    std::vector<uint64_t> m_dynamicSeen; // the same per dynamic light (absent ones are kept unlit)
    // For updates of only what changed (updateChanged), kept by the updates
    // that compare everything: the input this hierarchy last took (its
    // InputChanges::serial, 0: unnumbered), each input light's place in the
    // sorted input (m_order inverted), each sorted light's slot, which dynamic
    // slots have a light, the static slots gone long enough to drop at the next
    // build and the update the next of the others is.
    uint64_t m_inputSerial = 0;
    // The last update that matched the input to the slots (each present
    // static slot was seen then): what a slot that leaves records as its last
    // sighting, as one stamped by every such update would.
    uint64_t m_lastMatched = 0;
    std::vector<uint32_t> m_position, m_slotOf;
    std::vector<uint8_t> m_dynamicPresent;
    std::vector<uint8_t> m_returned; // appendDynamic: the dynamic slots their lights return to
    uint32_t m_retired = 0, m_stale = 0;
    uint64_t m_nextStale = ~0ull;
    // significance's comparison with its snapshot, per sorted light (its
    // energy, its share of the change and its snapshot light, ~0u: none) and
    // in sum (the change, and the snapshot's and the input's energy): an
    // update of a few lights moves the sums by theirs. Valid while sorted
    // positions are those significance last saw.
    std::vector<double> m_lightEnergies, m_lightChanges;
    std::vector<uint32_t> m_snapshotOf;
    double m_changedEnergy = 0, m_snapshotEnergy = 0, m_inputEnergy = 0;
    bool m_significanceValid = false;
    // Scratch of updateChanged (storage kept): changed input index and
    // sorted position, the lights they replaced, nodes to refit.
    std::vector<std::pair<uint32_t, uint32_t>> m_changed;
    std::vector<SphereLight> m_replaced;
    std::vector<uint32_t> m_refit;
    std::vector<uint8_t> m_refitMarks; // per node, all zero between updates
    // Scratch of update (storage kept): see there.
    std::vector<uint32_t> m_extraIndex, m_mergeSource;
    std::vector<uint64_t> m_mergeStamps, m_mergeSeen;
    std::vector<uint32_t> m_mergeOrigin; // per merged dynamic light: its dynamic slot before, ~0u: none
    bool m_split = false; // root -> static part, dynamic part
    bool m_deferBuilds = false, m_forceBuild = false;
    friend class LightTreeBuilds;
    // Static and dynamic emitters; a part without lights keeps one unlit slot.
    uint32_t m_staticReal = 0, m_dynamicReal = 0;
    uint32_t m_staticCount = 0, m_staticNodes = 0, m_staticDepth = 0;
    uint32_t m_splitDepthLimit = 0; // buildInto: cost-chosen splits above this level
    uint64_t m_update = kSettle, m_builtAt = 0, m_due = ~0ull;
  };
  // Updates a light tree and makes its due builds on another thread, for trees
  // whose build would hold up the frame (125,000 lights: 65 ms). The build
  // starts from a copy of what it needs of the tree; the tree goes on being
  // updated meanwhile, and the built one takes its place, brought up to date
  // by the changes since, when it is ready. A tree of at most
  // LightBvh::kSmallBuild lights is built in place, as is the first one.
  class LightTreeBuilds {
  public:
    void update(LightBvh &tree, std::span<const SphereLight> lights, const LightBvh::InputChanges &changes);
    // Waits for the build in progress, if any (tests).
    void wait() const {
      if (m_work && m_work->running.valid())
        m_work->running.wait();
    }
    uint64_t started = 0, taken = 0, dropped = 0; // builds

  private:
    struct Work {
      LightBvh tree; // kept from build to build, for its storage
      std::vector<SphereLight> input;
      uint64_t serial = 0, builds = 0, dynamicBuilds = 0;
      size_t lights = 0;
      std::vector<std::pair<uint32_t, uint32_t>> ranges; // changed since, of the first `lights`
      bool dropped = false;                              // the input's layout changed: what is being built fits no more
      std::future<void> running;                         // last: waits for the thread before the rest goes
    };
    void start(LightBvh &tree, size_t lights, uint64_t serial);
    std::unique_ptr<Work> m_work;
  };
} // namespace remix::scene
