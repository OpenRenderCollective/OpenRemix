#pragma once
#include "scene/emission.h"
#include "scene/light_bvh.h"
#include "scene/static_scene.h"
#include "scene/trace_frame.h"
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace remix::scene {
  // The light tree's input, gathered every frame: the sphere lights, then the
  // static set's emitters (StaticScene::emitting), then the frame's emitter
  // runs, each light once, leaving out those without size (and every emitter
  // when emissive lights are off). Kept from frame to frame with the sources
  // its parts came from (a run keeps its place while it is not drawn: Run): a
  // part whose source is last frame's (the same emitters of a static unit, the
  // same immutable run) is not gathered again unless
  // its emission is filtered (EmissionHistory). When every part kept its place
  // and size the input keeps its layout, and the gather names the ranges of it
  // that changed (LightBvh::InputChanges): a level's emitters at rest are then
  // neither copied nor compared, by the gather or by the light tree.
  class LightGather {
  public:
    struct Settings {
      bool emissiveLights = true; // emitters at all
      bool filterEmission = false; // static units' textured emitters go through the history
      bool operator==(const Settings &) const = default;
    };
    // This frame's input (kept here until the next call). `changes` numbers
    // it and, when the layout is last frame's, names what changed.
    const std::vector<SphereLight> &gather(std::span<const SphereLight> spheres, const TraceFrame &frame,
                                           const StaticScene *statics, EmissionHistory &history,
                                           const Settings &settings, LightBvh::InputChanges &changes);
    const std::vector<SphereLight> &lights() const { return m_lights; }
    // The input's first lights are the sphere lights' places (SpherePlace).
    size_t sphereCount() const { return m_segments.empty() ? 0 : m_segments[0].count; }
    // Lights gathered again last call (the rest were kept in place or copied).
    size_t regathered() const { return m_staging.size(); }

  private:
    // One part of the input: the spheres (no source), a static unit (its slot
    // + 1, its generation) or a run (its list, kept alive by m_held so that
    // its address names it).
    struct Segment {
      const void *source = nullptr;
      uint64_t token = 0;
      uint32_t first = 0, count = 0;
      bool animated = false, dynamic = false;
    };
    std::vector<Segment> m_segments, m_next;
    // A run keeps the place it took when first seen (by its surface: its
    // first light's group), also while the host does not draw it (until its
    // surface joins the static set, whose emitters come before): its lights
    // stay in the input, unlit, and light up in place when it returns. Props
    // going in and out of the host's view changed the layout several times a
    // second in a large Portal 2 map, and each change made the light tree
    // match, order and upload all of its 125,000 lights again: 20 ms. Runs
    // not seen for kForget gathers are dropped, together.
    // A run's lights are named by the run's place (group, rank and
    // identity), so a surface seen for the first time can take over the place
    // of one that is gone for good (its mesh was destroyed), the nearest that
    // fits, or of the same mesh drawn under another identity in the last
    // gather: to the tree its lights moved. Flames and sparks are a new mesh
    // every frame; each was appended (the whole dynamic part rebuilt every
    // frame, 5 ms) and stayed unlit for minutes, 57,000 lights for 5,591 lit
    // ones. A place has as many lights as its first surface; a smaller one
    // leaves the rest unlit, a larger one gets a place of its own.
    struct Run {
      uint64_t key = 0, seen = 0;
      uint64_t group = 0;    // of its lights, the place's own
      uint32_t triangle = 0; // SphereLight::triangle of them all
      bool vacant = false;   // its surface outgrew it: free
      std::weak_ptr<const Surface> surface;
      uint32_t first = 0, count = 0; // its segment's, in m_lights
      uint32_t pending = ~0u;        // its run in the frame being gathered (~0u: absent)
      bool dynamic = false;          // a dynamic instance's (it stays one)
      bool joined = false;           // its surface joined the static set: dropped
    };
    static constexpr uint64_t kForget = 36000;
    // Runs of other than dynamic instances are dropped at once when their
    // unlit lights are more than kOtherLights and an eighth of the input: a
    // surface that is not an instance's may never be drawn again (a mesh
    // made anew every frame). (Not by their age alone: a surface back after
    // half a minute was a new layout when it was let go, and every light
    // matched and uploaded again for it.)
    static constexpr uint64_t kForgetOther = 1800;
    static constexpr size_t kOtherLights = 4096;
    // Runs of either kind go after kForgetOther gathers once the
    // unlit lights of absent runs are more than the rest of the input (and
    // kOtherLights): the last level's, whose surfaces are never drawn again,
    // and those of meshes a host makes anew. Kept for kForget they were most
    // of the input after a few levels (290,000 of 350,000 lights, a quarter
    // of an hour into Portal 2), and each surface that came into view then
    // rebuilt a dynamic part of that size and uploaded every light: 60 to
    // 80 ms a time, several times a minute.
    std::vector<Run> m_runs;
    static constexpr size_t kTakeOver = 64; // new surfaces of a gather that look for a place (a level's are appended)
    uint64_t m_places = 0;                  // given so far
    std::vector<uint32_t> m_free;           // this gather's places to take over
    std::vector<std::pair<uint32_t, uint32_t>> m_byRank;
    static bool gone(const Run &run);
    void takePlaces(const TraceFrame &frame, size_t known);
    std::unordered_map<uint64_t, uint32_t> m_runIndex;
    std::vector<uint32_t> m_nextRun; // per next segment: its run in m_runs, ~0u: none
    // The oldest sighting of an absent run, of one that is not a dynamic
    // instance's, and the lights of those.
    uint64_t m_oldestAbsent = ~0ull, m_oldestOtherAbsent = ~0ull;
    size_t m_otherAbsent = 0, m_absent = 0; // m_absent: the lights of all absent runs
    // A sphere light has a place among the input's first lights, found by its
    // identity, and the input names it by that place (its SphereLight::id is
    // the place's): one that leaves stays there unlit, one that returns lights
    // up there, and one that is new takes the unlit place nearest to it: the
    // tree groups its lights by where they were when it was built, and a light
    // in a place from across the map is hardly ever sampled. (A light its host
    // names anew as it moves, a train's lamps, so gets back the place it just
    // left. It took the one longest unlit before, another each frame, and
    // flickered with each one's odds, 0.6 % to 70 %.) A light
    // joining or leaving was otherwise another count or another identity in
    // the input, and the light tree matched, ordered and uploaded all of its
    // lights again: a 35 to 40 ms frame with a map's 278,000 emissive
    // triangles, several times a second where switched lights came and went
    // (Portal 2). To the tree a place taken over is a light that moved. Only
    // with every place lit do the places grow, by kSpherePlaces (unlit, at
    // the new light), which is a new layout.
    struct SpherePlace {
      uint64_t id = 0, seen = 0; // the light's own identity (0: never used), the gather it was last given in
      SphereLight light;
    };
    static constexpr size_t kSpherePlaces = 16;
    std::vector<SpherePlace> m_spherePlaces;
    std::unordered_map<uint64_t, uint32_t> m_sphereIndex; // by SpherePlace::id
    std::vector<uint32_t> m_sphereNew;                    // this gather's lights without a place yet
    void placeSpheres(std::span<const SphereLight> spheres);
    void forgetRuns();
    void indexRuns(); // m_runIndex from m_runs
    std::vector<std::shared_ptr<const std::vector<SphereLight>>> m_held, m_nextHeld;
    // Per next segment: where its lights start in m_staging, ~0u: kept.
    std::vector<uint32_t> m_fresh;
    std::vector<SphereLight> m_lights, m_spare, m_staging;
    Settings m_settings;
    uint64_t m_serial = 0;
    bool m_valid = false;
  };
} // namespace remix::scene
