// Physics effects (remix_physics_ext.h): each Present, before the frame's
// snapshot, the registry's explosions step NVIDIA Flow's simulation; the
// volume it read back and a sphere light for each of its fires go into the
// frame (NativeResources::flowRender, the API scene's lights).
#include "runtime/flow_targets.h"
#include "runtime/runtime.h"
#include "scene/physics.h"
#if REMIX_HAS_FLOW
#include "physics/flow_movers.h"
#include "physics/flow_scene.h"
#include "physics/flow_simulation.h"
#include "physics/flow_volume.h"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace remix {
  namespace {
#if REMIX_HAS_FLOW
    // Triangles one explosion's smoke may meet, at most.
    constexpr size_t siteTriangles = 20000;

    // Surfaces' object-space bounds, computed here (Surface's own cache
    // belongs to the threads that pick and render).
    struct BoundsCache {
      struct Entry {
        std::weak_ptr<scene::Surface> surface;
        physics::FlowBounds bounds;
      };
      std::unordered_map<const scene::Surface *, Entry> entries;
      const physics::FlowBounds &get(const std::shared_ptr<scene::Surface> &surface) {
        auto &entry = entries[surface.get()];
        if (entry.surface.lock() != surface) {
          entry.surface = surface;
          auto &b = entry.bounds;
          for (int k = 0; k < 3; ++k)
            b.min[k] = 1e30f, b.max[k] = -1e30f;
          for (const auto &v : surface->vertices)
            for (int k = 0; k < 3; ++k)
              b.min[k] = std::min(b.min[k], v.position[k]), b.max[k] = std::max(b.max[k], v.position[k]);
        }
        return entry.bounds;
      }
      // Forget surfaces gone (a level change).
      void prune() {
        for (auto it = entries.begin(); it != entries.end();)
          it = it->second.surface.expired() ? entries.erase(it) : std::next(it);
      }
    };

    // An explosion's scene, gathered once when it starts: the triangles
    // within its smoke's reach (the static set's and this frame's opaque,
    // unskinned world draws) and how far below it the ground is.
    struct GatheredSite {
      uint64_t handle = 0;
      float position[3] = {};
      physics::FlowTriangles triangles;
      float ground = -1;
    };
    GatheredSite gatherSite(const NativeResources &resources, BoundsCache &cache, uint64_t handle,
                            const float position[3], float r, uint32_t upAxis, bool drawsToo) {
      GatheredSite site;
      site.handle = handle;
      std::copy(position, position + 3, site.position);
      physics::FlowBounds region;
      for (int k = 0; k < 3; ++k) {
        // Out along the ground to the dust's reach; up to the column's.
        const bool up = uint32_t(k) == upAxis;
        region.min[k] = position[k] - (up ? 1.6f : 3.f) * r;
        region.max[k] = position[k] + (up ? 4.f : 3.f) * r;
      }
      bool room = true;
      auto crop = [&](const std::shared_ptr<scene::Surface> &surface, const float *model, uint32_t firstIndex,
                      uint32_t indexCount, int64_t vertexOffset) {
        if (!room || !surface || surface->vertices.empty() || surface->indices.empty() || surface->bonesPerVertex)
          return;
        if (!physics::transformBounds(cache.get(surface), model).overlaps(region))
          return;
        // A draw's count of 0: all of its surface (as the raster passes take it).
        if (indexCount == 0)
          firstIndex = 0, indexCount = uint32_t(surface->indices.size());
        firstIndex = std::min<uint32_t>(firstIndex, uint32_t(surface->indices.size()));
        indexCount = std::min<uint32_t>(indexCount, uint32_t(surface->indices.size()) - firstIndex);
        room = physics::cropTriangles(surface->vertices[0].position, sizeof(scene::Vertex) / sizeof(float),
                                      surface->vertices.size(), surface->indices.data() + firstIndex, indexCount,
                                      vertexOffset, model, region, site.triangles, siteTriangles);
      };
      if (resources.staticDrawn())
        resources.forEachStatic([&](const scene::RetainedInstance &entry) {
          const auto mesh = resources.findMesh(entry.description.mesh);
          if (!mesh)
            return;
          auto each = [&](const scene::Matrix &model) {
            for (const auto &surface : mesh->surfaces)
              crop(surface, model.data(), 0, uint32_t(surface ? surface->indices.size() : 0), 0);
          };
          if (entry.locals.empty())
            each(entry.description.model);
          else
            for (const auto &local : entry.locals)
              each(scene::multiply(entry.description.model, local));
        });
      for (const auto &d : resources.draws()) {
        if (!drawsToo || !d.traced() || d.viewModel || d.blend.enabled || d.bones || d.decal)
          continue;
        crop(d.surface, d.model.data(), d.firstIndex, d.indexCount, d.vertexOffset);
      }
      float down[3] = {};
      down[upAxis] = -1;
      site.ground = physics::castRay(site.triangles, position, down, 1.5f * r);
      return site;
    }

    // The scene around what a simulation shows now: each site gathered as it
    // starts, dropped as it ends.
    struct SiteRequest {
      uint64_t handle = 0;
      float position[3] = {};
      float radius = 1;
      bool flame = false; // may move, and what burns must not stop its own flames
    };
    struct SiteSet {
      std::vector<GatheredSite> sites;
      physics::FlowTriangles collision;
      uint64_t version = 0;
      void update(const std::vector<SiteRequest> &wanted, const NativeResources &resources, BoundsCache &cache,
                  uint32_t upAxis) {
        const size_t before = sites.size();
        std::erase_if(sites, [&](const GatheredSite &site) {
          return std::none_of(wanted.begin(), wanted.end(), [&](const SiteRequest &w) {
            if (w.handle != site.handle)
              return false;
            float d2 = 0;
            for (int k = 0; k < 3; ++k)
              d2 += (w.position[k] - site.position[k]) * (w.position[k] - site.position[k]);
            return !w.flame || d2 < w.radius * w.radius; // a fire that moved away is gathered again
          });
        });
        bool changed = sites.size() != before;
        for (const auto &w : wanted) {
          if (std::any_of(sites.begin(), sites.end(), [&](const GatheredSite &s) { return s.handle == w.handle; }))
            continue;
          if (sites.empty())
            cache.prune();
          sites.push_back(gatherSite(resources, cache, w.handle, w.position, w.radius, upAxis,
                                     !w.flame || !resources.staticDrawn()));
          changed = true;
          if (const char *v = std::getenv("REMIX_FLOW_PROFILE"); v && *v == '1')
            std::fprintf(
                stderr,
                "[remix] flow site %llx: %zu triangles, ground %.3g (radius %.3g, up %u, static %d, %zu draws)\n",
                (unsigned long long)w.handle, sites.back().triangles.count(), sites.back().ground, w.radius, upAxis,
                int(resources.staticDrawn()), resources.draws().size());
        }
        if (!changed)
          return;
        collision.positions.clear();
        for (const auto &site : sites)
          collision.positions.insert(collision.positions.end(), site.triangles.positions.begin(),
                                     site.triangles.positions.end());
        ++version;
      }
      physics::FlowScene scene(bool collide) const {
        physics::FlowScene out;
        if (collide) {
          out.collision = &collision;
          out.collisionVersion = version;
        }
        for (const auto &site : sites)
          out.sites.push_back({site.handle, site.ground});
        return out;
      }
    };

    // A blast or two and a few fires have fewer: past this the simulations step
    // half as often, all of them together about as dear as those.
    constexpr uint32_t heavyBlocks = 900;

    // Flow's steps are recorded and submitted here, beside the frame: they are
    // on its own Vulkan device, and nobody waits for them but the next ones.
    class StepThread {
    public:
      ~StepThread() {
        {
          std::lock_guard guard(m_lock);
          m_stop = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable())
          m_thread.join();
      }
      // Whether what was given is done, a moment later at most: then what the
      // steps use is the caller's again.
      bool done(std::chrono::microseconds within) {
        std::unique_lock guard(m_lock);
        return m_done.wait_for(guard, within, [&] { return !m_work; });
      }
      // After done().
      void run(std::function<void()> work) {
        {
          std::lock_guard guard(m_lock);
          m_work = std::move(work);
          if (!m_thread.joinable())
            m_thread = std::thread([this] { loop(); });
        }
        m_wake.notify_all();
      }

    private:
      void loop() {
        std::unique_lock guard(m_lock);
        for (;;) {
          m_wake.wait(guard, [&] { return m_stop || m_work; });
          if (!m_work)
            return;
          guard.unlock();
          m_work(); // (nobody replaces it before it is done)
          guard.lock();
          m_work = {};
          m_done.notify_all();
        }
      }
      std::mutex m_lock;
      std::condition_variable m_wake, m_done;
      std::function<void()> m_work;
      bool m_stop = false;
      std::thread m_thread;
    };
#endif
  } // namespace

  struct RemixNativeRuntime::PhysicsRuntime {
#if REMIX_HAS_FLOW
    std::unique_ptr<FlowTargets> targets, fireTargets, vapourTargets; // outlive the simulations below
    // Explosions; steady flames; steam and light smoke.
    std::unique_ptr<physics::FlowSimulation> simulation, fires, vapour;
    std::vector<scene::FlowRender::Blast> blasts; // the last few
    uint64_t blastSerial = 0;
    struct Started {
      std::unique_ptr<physics::FlowSimulation> simulation;
      std::string error;
    };
    std::future<Started> starting, firesStarting, vapourStarting; // those being made ready
    std::chrono::steady_clock::time_point startedAt; // the last of them
    // The destructor of a future waits, and a start can take minutes: one that
    // is not ready is left to itself.
    static void leave(std::future<Started> &start) {
      if (start.valid() && start.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        new std::future<Started>(std::move(start));
      start = {};
    }
    ~PhysicsRuntime() {
      leave(starting), leave(firesStarting), leave(vapourStarting);
    }
#endif
    bool failed = false, firesFailed = false, vapourFailed = false;
    bool computeQueue = false;            // the simulations' (PhysicsSettings::computeQueue)
    float fireCells = 0, vapourCells = 0; // metres (physics::flowCells); 0: nothing burns, no steam
    double firesCrowded = 0, vapourCrowded = 0; // seconds their grids have been full
    double pace = 0;                      // seconds a frame, smoothed
    bool slow = false;
    double clock = 0;                         // seconds the simulations have been given
    uint32_t blocks = 0;                      // theirs, at the last frame
    bool heavy = false;                       // so many that each steps less often
    std::vector<scene::Splatter> splatters;   // the last hits
    std::vector<remixapi_LightHandle> lights; // runtime-owned, by slot
#if REMIX_HAS_FLOW
    BoundsCache bounds;
#endif
#if REMIX_HAS_FLOW
    SiteSet sites, fireSites, vapourSites;
    // The simulations' volumes last shown, and a count of their changes.
    std::array<std::shared_ptr<const scene::FlowVolume>, 3> volumes;
    // What moves through them, and each mesh as the balls it moves as.
    physics::FlowMovers movers;
    struct Body {
      std::weak_ptr<scene::Surface> surface;
      physics::MoverBody body;
    };
    std::unordered_map<const scene::Surface *, Body> bodies;
    // Plumes of steam that rise off water, and fires it put out (by group: how long ago).
    struct Plume {
      float position[3] = {}, radius = 1, energy = 1; // units
      double age = 0;
      uint64_t group = 0;
    };
    std::vector<Plume> plumes;
    // Shots whose way through the smoke stays open yet.
    struct Shot {
      scene::VolumeSource source;
      double age = 0;
    };
    std::vector<Shot> shots;
    uint64_t plumeSerial = 0;
    std::unordered_map<uint64_t, double> drowned;
    double steamSince = 1e30; // seconds since the runtime's own vapour last came
    uint64_t version = 0;
    StepThread steps; // last: it ends before what it steps
#endif
  };

  void RemixNativeRuntime::PhysicsDeleter::operator()(PhysicsRuntime *physics) const { delete physics; }

  namespace {
    // Radiance of a sphere of radius `meters` that sends out `power` (a
    // volume's emission integrated over it, per steradian): its flux
    // 4 pi^2 r^2 L matches the volume's 4 pi P.
    float sphereRadiance(float power, float meters) { return power / (3.14159265f * std::max(meters * meters, 1e-6f)); }

#if REMIX_HAS_FLOW
    // Balls that throw the gas outwards around a point.
    void burst(const float (&centre)[3], float radius, float speed, float firm, std::vector<physics::FlowPush> &out) {
      for (int i = 0; i < 14; ++i) { // a cube's sides and corners
        float way[3] = {};
        if (i < 6)
          way[i / 2] = i % 2 ? 1.f : -1.f;
        else
          for (int k = 0; k < 3; ++k)
            way[k] = (i - 6) >> k & 1 ? .57735f : -.57735f;
        physics::FlowPush push;
        for (int k = 0; k < 3; ++k) {
          push.position[k] = centre[k] + way[k] * radius * .6f;
          push.velocity[k] = way[k] * speed;
        }
        push.radius = radius * .42f;
        push.firm = firm;
        out.push_back(push);
      }
    }

    // What moves the smoke and the fire this frame: what the host says does,
    // new explosions near what was there before, and what moves in the scene.
    template <class State>
    void gatherPushes(State &state, const scene::PhysicsFrame &frame, const NativeResources &resources,
                      const float *eye, double seconds, float metersPerUnit, uint32_t upAxis, float strength,
                      std::array<std::vector<physics::FlowPush>, 3> &out) {
      constexpr size_t mostPushes = 64, mostShots = 640; // balls, of each simulation
      const float units = 1 / metersPerUnit;
      // Where there is any (the volumes last shown, and a little around them).
      std::array<std::vector<physics::FlowBounds>, 3> regions;
      bool any = false;
      for (size_t kind = 0; kind < regions.size(); ++kind)
        if (const auto &volume = state.volumes[kind])
          for (const auto &box : volume->boxes) {
            physics::FlowBounds b;
            for (int k = 0; k < 3; ++k)
              b.min[k] = box.min[k] - .3f * units, b.max[k] = box.max[k] + .3f * units;
            regions[kind].push_back(b);
            any = true;
          }
      const auto give = [&](const physics::FlowPush &push) {
        physics::FlowBounds ball;
        for (int k = 0; k < 3; ++k)
          ball.min[k] = push.position[k] - push.radius, ball.max[k] = push.position[k] + push.radius;
        for (size_t kind = 0; kind < regions.size(); ++kind)
          if (out[kind].size() < mostPushes &&
              std::any_of(regions[kind].begin(), regions[kind].end(), [&](const auto &r) { return r.overlaps(ball); }))
            out[kind].push_back(push);
      };
      state.movers.begin(seconds, metersPerUnit);
      if (!any) {
        state.movers.end(0);
        state.shots.clear();
        return;
      }
      for (const auto &source : frame.pushes) {
        physics::FlowPush push;
        push.radius = source.radius;
        if (source.flags & REMIXAPI_VOLUME_SOURCE_PUSH_EXT) {
          std::copy_n(source.position, 3, push.position);
          std::copy_n(source.velocity, 3, push.velocity);
          push.firm = std::min(source.density * strength, 1.f);
          give(push);
        } else if (state.shots.size() < 24)
          state.shots.push_back({source});
      }
      // A shot: a row of balls along what of its way lies in the smoke, open
      // for a moment and closing from the outside.
      constexpr double open = .22;
      for (auto &shot : state.shots) {
        const auto &source = shot.source;
        const float left = float(1 - shot.age / open);
        physics::FlowPush push;
        push.once = shot.age == 0;
        shot.age += seconds;
        float length = 0;
        for (int k = 0; k < 3; ++k)
          length += source.velocity[k] * source.velocity[k];
        length = std::sqrt(length);
        if (!(length > 0))
          continue;
        push.cut = true;
        push.radius = std::max(source.radius * (.45f + .55f * left), .05f * units);
        push.firm = std::min(.3f * strength * left, 1.f);
        for (int k = 0; k < 3; ++k)
          push.velocity[k] = source.velocity[k] / length * 6 * units;
        for (size_t kind = 0; kind < regions.size(); ++kind)
          for (const auto &r : regions[kind]) {
            float from = 0, to = 1;
            for (int k = 0; k < 3; ++k) {
              const float v = source.velocity[k];
              if (std::fabs(v) < 1e-9f) {
                if (source.position[k] < r.min[k] || source.position[k] > r.max[k])
                  to = -1;
                continue;
              }
              const float a = (r.min[k] - source.position[k]) / v, b = (r.max[k] - source.position[k]) / v;
              from = std::max(from, std::min(a, b)), to = std::min(to, std::max(a, b));
            }
            const float step = push.radius * 1.3f / length;
            for (float t = from; t <= to && out[kind].size() < mostShots; t += step) {
              for (int k = 0; k < 3; ++k)
                push.position[k] = source.position[k] + source.velocity[k] * t;
              out[kind].push_back(push);
            }
          }
      }
      std::erase_if(state.shots, [](const auto &s) { return s.age > open; });
      // An explosion throws the smoke that was there aside. (Not its own: the
      // explosions' takes part only where another left some.)
      for (const auto &e : frame.explosions) {
        if (e.age > .1)
          continue;
        const bool others =
            std::any_of(frame.explosions.begin(), frame.explosions.end(), [&](const scene::Explosion &o) {
              float d2 = 0;
              for (int k = 0; k < 3; ++k)
                d2 += (o.position[k] - e.position[k]) * (o.position[k] - e.position[k]);
              return o.age > .7 && d2 < 9 * (e.radius + o.radius) * (e.radius + o.radius);
            });
        std::vector<physics::FlowPush> around;
        burst(e.position, e.radius * 2, 9 * units * std::sqrt(std::max(e.energy, .1f)), std::min(.6f * strength, 1.f),
              around);
        for (size_t kind = others ? 0 : 1; kind < out.size(); ++kind)
          if (!regions[kind].empty())
            out[kind].insert(out[kind].end(), around.begin(), around.end());
      }
      // The scene's things.
      std::erase_if(state.bodies, [](const auto &b) { return b.second.surface.expired(); });
      const auto reaches = [&](physics::FlowBounds b) {
        for (int k = 0; k < 3; ++k)
          b.min[k] -= units, b.max[k] += units;
        return std::any_of(regions.begin(), regions.end(), [&](const auto &list) {
          return std::any_of(list.begin(), list.end(), [&](const auto &r) { return r.overlaps(b); });
        });
      };
      for (const auto &d : resources.draws()) {
        if (!d.traced() || d.viewModel || d.blend.enabled || d.decal || d.water || d.waterSpray || d.bloodDrops ||
            !d.surface || d.surface->vertices.empty() || !d.instanceId || d.classification == 0)
          continue;
        const bool skinned = d.bones && !d.bones->empty() && d.surface->bonesPerVertex;
        auto &known = state.bodies[d.surface.get()];
        if (known.surface.lock() != d.surface) {
          known.surface = d.surface;
          const auto &s = *d.surface;
          known.body = skinned && s.weights.size() >= s.vertices.size() * s.bonesPerVertex &&
                               s.bones.size() >= s.vertices.size() * s.bonesPerVertex
                           ? physics::skinnedBody(s.vertices[0].position, sizeof(scene::Vertex) / sizeof(float),
                                                  s.vertices.size(), s.weights.data(), s.bones.data(), s.bonesPerVertex)
                           : physics::rigidBody(state.bounds.get(d.surface));
        }
        if (known.body.balls.empty() || known.body.skinned != skinned)
          continue;
        physics::FlowBounds box;
        if (skinned) { // (where its first bone's ball is, and a person around it)
          const auto &ball = known.body.balls.front();
          if (ball.bone >= d.bones->size())
            continue;
          const auto &m = (*d.bones)[ball.bone];
          for (int k = 0; k < 3; ++k) {
            const float at = m[k] * ball.centre[0] + m[4 + k] * ball.centre[1] + m[8 + k] * ball.centre[2] + m[12 + k];
            box.min[k] = at - 1.5f * units, box.max[k] = at + 1.5f * units;
          }
        } else
          box = physics::transformBounds(state.bounds.get(d.surface), d.model.data());
        // (What is as large as a room is the map's: a door at most.)
        float largest = 0;
        for (int k = 0; k < 3; ++k)
          largest = std::max(largest, box.max[k] - box.min[k]);
        if (largest * metersPerUnit > 8 || !reaches(box))
          continue;
        state.movers.add(d.instanceId * 0x9e3779b97f4a7c15ull ^ (uint64_t(d.surfaceIndex) << 32 | d.instanceIndex),
                         known.body, d.model.data(), skinned ? (*d.bones)[0].data() : nullptr,
                         skinned ? d.bones->size() : 0);
      }
      // Whoever holds the camera.
      if (eye)
        for (int i = 0; i < 3; ++i) {
          float at[3] = {eye[0], eye[1], eye[2]};
          at[upAxis] -= (.1f + .55f * float(i)) * units;
          state.movers.add(1 + uint64_t(i), at, .28f * units);
        }
      for (const auto &ball : state.movers.end(mostPushes)) {
        physics::FlowPush push;
        std::copy_n(ball.position, 3, push.position);
        std::copy_n(ball.velocity, 3, push.velocity);
        push.radius = ball.radius * 1.35f; // (what it drags along, too)
        push.firm = std::min(.8f * strength, 1.f);
        give(push);
      }
    }

    // Water and fire: explosions below the surface, and what strikes it hard,
    // throw a plume of steam and mist off it; fire below it is out, and hisses
    // for a moment.
    template <class State>
    void steamOffWater(State &state, scene::PhysicsFrame &frame, float metersPerUnit, const PathTracer &tracer) {
      const float units = 1 / std::max(metersPerUnit, 1e-6f);
      const uint32_t up = std::min(frame.upAxis, 2u);
      const auto plume = [&](const float (&at)[3], float height, float radius, float energy) {
        typename State::Plume made;
        std::copy_n(at, 3, made.position);
        made.position[up] = height;
        made.radius = radius;
        made.energy = energy;
        made.group = (1ull << 62) + ++state.plumeSerial;
        if (state.plumes.size() < 8)
          state.plumes.push_back(made);
      };
      float height = 0;
      for (auto &e : frame.explosions)
        if (e.started && tracer.waterOver(e.position, std::max(e.radius * 1.5f, 3 * units), height)) {
          const float depth = (height - e.position[up]) / std::max(e.radius, 1e-6f);
          plume(e.position, height, e.radius * .22f, e.energy * std::max(1 - depth * .5f, .2f));
        }
      // (A ring as wide as a person is no bullet's.)
      for (const auto &splash : frame.splashes)
        if (splash.radius * metersPerUnit > .7f)
          plume(splash.position, splash.position[up], splash.radius * .6f, std::min(splash.density, 1.5f));
      std::function<void(const float (&)[3], float, uint64_t)> belongs;
      state.steamSince += frame.seconds;
      const auto emit = [&](const float (&at)[3], float radius, float density, float rise, uint64_t group) {
        scene::VolumeSource v;
        v.flags = REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT;
        std::copy_n(at, 3, v.position);
        v.velocity[up] = rise;
        v.radius = radius;
        v.density = density;
        v.group = group;
        frame.vapours.push_back(v);
        state.steamSince = 0;
        belongs(at, radius, group);
      };
      belongs = [&](const float (&at)[3], float radius, uint64_t group) {
        auto g = std::find_if(frame.groups.begin(), frame.groups.end(),
                              [&](const scene::SourceGroup &o) { return o.vapour && o.id == group; });
        if (g == frame.groups.end()) {
          scene::SourceGroup made;
          made.id = group;
          made.vapour = true;
          for (int k = 0; k < 3; ++k)
            made.min[k] = at[k] - radius, made.max[k] = at[k] + radius;
          frame.groups.push_back(made);
        }
      };
      for (auto &p : state.plumes) {
        const float t = float(p.age / .45);
        if (t < 1) {
          // The spray the water throws is drawn as drops (pathtrace, water waves);
          // this is the mist it drags along: a jet no wider than the blast
          // broke the surface, thin at its top, and a low skirt around its foot.
          const float speed = (9 + 5 * std::sqrt(p.energy)) * units * (1 - .6f * t);
          float at[3] = {p.position[0], p.position[1], p.position[2]};
          for (int i = 0; i < 7; ++i) {
            const float along = float(i) / 6;
            // (Off the axis, by turns: a wisp, not a row of balls.)
            const float turn = 2.4f * float(i) + 9 * t + float(p.group % 7),
                        aside = p.radius * .45f * (1 - .5f * along);
            at[up] = p.position[up] + p.radius * (.2f + (1.5f + 3 * t) * along);
            at[up == 0 ? 1 : 0] = p.position[up == 0 ? 1 : 0] + std::cos(turn) * aside;
            at[up == 2 ? 1 : 2] = p.position[up == 2 ? 1 : 2] + std::sin(turn) * aside;
            emit(at, p.radius * (.95f - .45f * along), .22f * (1 - t) * (1 - .6f * along), speed, p.group);
          }
          for (int i = 0; i < 6; ++i) {
            const float angle = float(i) * 1.0472f + float(p.group % 7);
            float ring[3] = {p.position[0], p.position[1], p.position[2]};
            ring[up == 0 ? 1 : 0] += std::cos(angle) * p.radius * (1.2f + t);
            ring[up == 2 ? 1 : 2] += std::sin(angle) * p.radius * (1.2f + t);
            ring[up] += p.radius * .15f;
            emit(ring, p.radius * .8f, .14f * (1 - t), speed * .2f, p.group);
          }
        }
        belongs(p.position, p.radius * 2, p.group); // (its scene, while its mist is about)
        p.age += frame.seconds;
      }
      std::erase_if(state.plumes, [](const auto &p) { return p.age > 8; });
      // Fire under water: out.
      std::vector<uint64_t> wet;
      const auto drown = [&](scene::VolumeSource &source, bool burns) {
        float surface = 0;
        if (!burns || !tracer.waterOver(source.position, 20 * units, surface))
          return false;
        const auto [entry, fresh] = state.drowned.try_emplace(source.group, 0.);
        if (std::find(wet.begin(), wet.end(), source.group) == wet.end())
          entry->second += frame.seconds;
        wet.push_back(source.group);
        if (entry->second < 1.6 && surface - source.position[up] < 1.5f * units &&
            std::count(wet.begin(), wet.end(), source.group) <= 8) {
          float at[3] = {source.position[0], source.position[1], source.position[2]};
          at[up] = surface + .15f * units;
          emit(at, std::max(source.radius * 3, .7f * units), 1.4f * float(1 - entry->second / 1.6), 2.2f * units,
               source.group ^ 1ull << 61);
        }
        return true;
      };
      std::erase_if(frame.flames, [&](auto &s) { return drown(s, true); });
      std::erase_if(frame.sources, [&](auto &s) { return drown(s, s.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT); });
      if (state.drowned.size() > 256)
        state.drowned.clear();
      std::erase_if(state.drowned, [&](const auto &d) {
        return std::none_of(frame.groups.begin(), frame.groups.end(), [&](const auto &g) { return g.id == d.first; });
      });
      frame.vapoursVisible |= state.steamSince < 8;
    }
#endif
  } // namespace

  void RemixNativeRuntime::destroyPhysics() {
    if (!m_physics)
      return;
    for (auto handle : m_physics->lights)
      if (handle)
        m_raster.destroyLight(handle);
    m_raster.setFlowRender({}); // (it holds the volumes, and they the targets)
    m_physics.reset();
  }

  void RemixNativeRuntime::publishPhysics() {
#if REMIX_HAS_FLOW
    // A step not done yet (a grid that grows takes tens of milliseconds) holds
    // no frame up: this one shows the smoke and the fires' light of the last.
    if (m_physics && !m_physics->steps.done(std::chrono::milliseconds(1))) {
      for (const auto light : m_physics->lights)
        if (light)
          m_raster.drawLight(light);
      return;
    }
#endif
    const auto now = std::chrono::steady_clock::now();
    // At most 0.1 s a frame (as the simulation steps), and none while the
    // scene loads: a stall (a pipeline build, a level load) pauses the
    // explosions rather than ending them unseen.
    const double seconds = m_physicsClock == std::chrono::steady_clock::time_point{} || m_loading
                               ? 0.0
                               : std::min(std::chrono::duration<double>(now - m_physicsClock).count(), .1);
    m_physicsClock = now;
    if (!m_physics)
      m_physics.reset(new PhysicsRuntime);
    auto &state = *m_physics;
    const auto &settings = m_profiles.current();
    const auto p = config::withQuality(settings.physics);
    auto &registry = scene::physics();
    const bool traced = m_pathTracer && m_backend == config::Backend::PathTrace;

    const uint32_t upAxis = settings.trace.volumetricUpAxis < 3 ? settings.trace.volumetricUpAxis : m_particleUpAxis;
    scene::PhysicsRegistry::PublishSettings publish;
    publish.enabled = p.flowEnabled && !state.failed;
    publish.seconds = seconds;
    publish.maxExplosions = p.maxExplosions;
    publish.maxSources = p.maxSources;
    publish.linger = p.linger;
    publish.metersPerUnit = settings.trace.sceneScale;
    publish.upAxis = upAxis;
    publish.spriteScale = p.spriteScale;
    std::array<float, 3> camera{};
    if (m_raster.cameraValid()) {
      const auto world = scene::inverse(m_raster.view(REMIXAPI_CAMERA_TYPE_WORLD));
      camera = {world[12], world[13], world[14]};
      publish.eye = camera.data();
    }
#if !REMIX_HAS_FLOW
    publish.enabled = false;
#endif
    auto frame = registry.publish(publish);

    scene::FlowRender render;
    render.temperatureMax = p.temperatureMax;
    for (size_t kind = 0; kind < render.media.size(); ++kind) {
      auto &medium = render.media[kind];
      medium.density = kind == 2 ? p.vapour.density : p.smokeDensity;
      std::copy_n(kind == 2 ? p.vapour.color : p.smokeColor, 3, medium.colour);
    }
#if REMIX_HAS_FLOW
    // How much of a large fire it is, 0 to 1. Through metres of flame the light
    // adds up to white: there the front hides the rest, burns less brightly and
    // with more between its hottest licks and the others.
    const float large =
        state.fireCells > 0 ? std::clamp((state.fireCells / std::max(p.fire.cellSize, 1e-3f) - 1) * 2, 0.f, 1.f) : 0.f;
    render.media[1].soot = p.fire.soot * large;
#endif
    render.marchSteps = p.marchSteps;
    auto blast = [&](const float (&position)[3], float radius, float strength) {
      state.blasts.push_back({++state.blastSerial, {position[0], position[1], position[2]}, radius, strength});
    };
    for (const auto &e : frame.explosions)
      if (e.started)
        blast(e.position, e.radius * .45f, 6 * std::sqrt(std::max(e.energy, 0.f)));
    for (const auto &splash : frame.splashes)
      blast(splash.position, splash.radius, 2.2f * splash.density);
    if (state.blasts.size() > 32)
      state.blasts.erase(state.blasts.begin(), state.blasts.end() - 32);
    render.blasts = state.blasts;
    if (!frame.splatters.empty()) {
      // (The published frame has no meshes to look the static set's up in.)
      const auto still = scene::bloodScene(m_raster);
      for (auto splatter : frame.splatters) {
        splatter.scene = still;
        state.splatters.push_back(std::move(splatter));
      }
    }
    if (state.splatters.size() > 256)
      state.splatters.erase(state.splatters.begin(), state.splatters.end() - 256);
    render.splatters = state.splatters;
    scene::FlowEmission emission;
    emission.temperatureMax = p.temperatureMax;
    emission.ignition = p.ignition;
    emission.kelvinMin = p.kelvinMin;
    emission.kelvinMax = p.kelvinMax;
    emission.scale = p.emissionScale;
    render.emission = scene::flowEmissionTable(emission);

    uint32_t flags = 0;
#if REMIX_HAS_FLOW
    // A simulation takes a third of a second to start (its device, memory and
    // pipelines): on a thread of its own as soon as a host asks for physics
    // effects, so that the first explosion does not wait. One that comes
    // sooner does, but not for long: without the driver's shader cache (a first
    // start, a new driver, a full cache) the pipelines take minutes. The
    // capabilities leave out what is still starting, so the host keeps its own
    // sprites that long.
    using Started = PhysicsRuntime::Started;
    auto begin = [&](std::future<Started> &starting, uint32_t maxBlocks, float cellSize) {
      std::array<uint8_t, 16> uuid{};
      if (m_physicalDevice) {
        VkPhysicalDeviceIDProperties id{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
        std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID), uuid.begin());
      }
      physics::FlowSettings warm;
      warm.maxBlocks = maxBlocks;
      warm.cellSize = cellSize;
      state.startedAt = std::chrono::steady_clock::now();
      starting = std::async(std::launch::async, [uuid, warm, queue = p.computeQueue] {
        uint8_t id[16];
        std::copy(uuid.begin(), uuid.end(), id);
        Started started;
        started.simulation = physics::FlowSimulation::create(id, queue, started.error);
        if (started.simulation)
          started.simulation->warm(warm);
        return started;
      });
    };
    auto start = [&](std::unique_ptr<physics::FlowSimulation> &simulation, std::future<Started> &starting, bool &failed,
                     bool needed, uint32_t maxBlocks, float cellSize, const char *what) {
      if (simulation || failed)
        return;
      if (!starting.valid()) {
        if (!needed && !(p.warmStart && traced && registry.asked()))
          return;
        begin(starting, maxBlocks, cellSize);
      }
      constexpr auto kLongestWait = std::chrono::milliseconds(500);
      if (starting.wait_until(needed ? state.startedAt + kLongestWait : std::chrono::steady_clock::time_point()) !=
          std::future_status::ready)
        return;
      Started started = starting.get();
      simulation = std::move(started.simulation);
      if (!simulation) {
        failed = true;
        std::fprintf(stderr, "[remix] Flow %s are off: %s\n", what, started.error.c_str());
      }
    };
    if (p.waterSteam && p.vapour.enabled && traced)
      steamOffWater(state, frame, settings.trace.sceneScale, *m_pathTracer);
    const auto blasts = frame.smokeFrame(), flames = frame.flameFrame(), vapours = frame.vapourFrame();
    if (state.computeQueue != p.computeQueue) { // they start again on the other queue
      state.computeQueue = p.computeQueue;
      for (auto *start : {&state.starting, &state.firesStarting, &state.vapourStarting})
        PhysicsRuntime::leave(*start);
      state.simulation.reset(), state.fires.reset(), state.vapour.reset();
    }
    if (publish.enabled) {
      start(state.simulation, state.starting, state.failed, !frame.empty(), p.maxBlocks, p.cellSize, "explosions");
      if (p.fire.enabled)
        start(state.fires, state.firesStarting, state.firesFailed, !flames.empty(), p.fire.maxBlocks, p.fire.cellSize,
              "fires");
      // (Nobody waits for this one: what comes before it is ready is not shown.)
      // It starts ahead too, after the others: a blast's own dust is vapour, and
      // while its device and pipelines were made the driver let no other thread
      // record or submit. The first explosion froze the picture for 80 ms.
      const bool ahead = p.warmStart && traced && registry.asked() && (state.simulation || state.failed) &&
                         (state.fires || state.firesFailed || !p.fire.enabled);
      if (p.vapour.enabled && !state.vapour && !state.vapourFailed &&
          (state.vapourStarting.valid() || !vapours.empty() || ahead)) {
        if (!state.vapourStarting.valid())
          begin(state.vapourStarting, p.vapour.maxBlocks, p.vapour.cellSize);
        start(state.vapour, state.vapourStarting, state.vapourFailed, false, p.vapour.maxBlocks, p.vapour.cellSize,
              "vapour");
      }
    }
    if (!p.flowEnabled)
      state.simulation.reset(); // its memory with it
    if (!p.flowEnabled || !p.fire.enabled)
      state.fires.reset();
    if (!p.flowEnabled || !p.vapour.enabled)
      state.vapour.reset();
    if (state.simulation || state.fires || state.vapour) {
      // Flow writes its smoke where the tracer reads it.
      // (Each simulation has buffers of its own: they differ in size.)
      auto shared = [&](std::unique_ptr<FlowTargets> &buffers, bool used) -> physics::FlowTargetSource {
        if (!buffers && used && m_flowSharing && p.sharedMemory)
          buffers = std::make_unique<FlowTargets>(m_physicalDevice, m_device);
        if (!buffers || buffers->failed())
          return {};
        if (!used || !p.sharedMemory) {
          buffers->trim();
          return {};
        }
        return [&buffers](uint64_t bytes) { return buffers->acquire(bytes); };
      };
      const float metersPerUnitFlow = std::max(settings.trace.sceneScale, 1e-6f);
      physics::FlowSettings flow;
      flow.cellSize = p.cellSize;
      flow.maxBlocks = p.maxBlocks;
      // Fewer steps for what is old, far or out of sight.
      std::array<float, 3> eye{};
      const float *clip = nullptr;
      if (m_raster.cameraValid()) {
        const auto world = scene::inverse(m_raster.view(REMIXAPI_CAMERA_TYPE_WORLD));
        eye = {world[12], world[13], world[14]};
        clip = &m_raster.camera(REMIXAPI_CAMERA_TYPE_WORLD)[0];
      }
      // (And where the frames are slow: a frame that steps twice is slower still.)
      if (seconds > 0)
        state.pace += (seconds - state.pace) * .1;
      state.slow = state.pace > (state.slow ? 1. / 55 : 1. / 45);
      state.clock += seconds;
      state.heavy = state.blocks > (state.heavy ? heavyBlocks * 3 / 4 : heavyBlocks);
      flow.clock = state.clock;
      auto rate = [&](const scene::PhysicsFrame &of) {
        return state.slow || state.heavy || physics::flowCalm(of, clip ? eye.data() : nullptr, clip, p.calmDistance)
                   ? std::min(p.stepsPerSecond, p.calmStepsPerSecond)
                   : p.stepsPerSecond;
      };
      flow.stepsPerSecond = rate(blasts);
      flow.smokeFade = p.smokeFade;
      flow.coolingRate = p.coolingRate;
      flow.buoyancy = p.buoyancy;
      flow.vorticity = p.vorticity;
      flow.turbulence = p.turbulence;
      flow.fuelDarkening = p.fuelDarkening;
      flow.expansion = p.expansion;
      flow.smokePerBurn = p.smokePerBurn;
      flow.sourceScale = p.sourceScale;
      flow.dustWeight = p.dustWeight;
      flow.burnRate = p.burnRate;
      flow.heatPerBurn = p.heatPerBurn;
      flow.dustSpread = p.dustSpread;
      flow.columnRise = p.columnRise;
      flow.spriteScale = p.spriteScale;
      flow.spriteHeat = p.spriteHeat;
      flow.spriteSmoke = p.spriteSmoke;
      flow.emission = emission;
      flow.smokeDensity = p.smokeDensity;
      {
        std::lock_guard lock(m_physicsSunLock);
        std::copy(std::begin(m_physicsSun), std::end(m_physicsSun), flow.toSun);
      }

      // Groups' sites are told apart by the top bit. A group's reach: what
      // its sources have covered, and at least a few metres (a smoke
      // grenade's cloud grows well past its first puffs).
      constexpr uint64_t groupSite = 1ull << 63;
      auto request = [&](const scene::SourceGroup &g, float least) {
        SiteRequest w;
        w.handle = g.id | groupSite;
        w.flame = g.flame;
        float extent = 0;
        for (int k = 0; k < 3; ++k) {
          w.position[k] = (g.min[k] + g.max[k]) * .5f;
          extent = std::max(extent, (g.max[k] - g.min[k]) * .5f);
        }
        w.radius = std::max(extent, least / metersPerUnitFlow);
        return w;
      };
      scene::PhysicsRegistry::SimulationReport report;
      auto count = [&](const scene::PhysicsRegistry::SimulationReport &r) {
        report.activeBlocks += r.activeBlocks;
        report.volumeBytes += r.volumeBytes;
        report.latencyFrames = std::max(report.latencyFrames, r.latencyFrames);
        report.milliseconds += r.milliseconds;
      };
      // Both simulations' boxes share the frame's.
      const int shown = int(state.simulation && !blasts.empty()) + int(state.fires && !flames.empty()) +
                        int(state.vapour && !vapours.empty());
      flow.maxBoxes = shown < 2 ? scene::flowVolumeSlots : shown == 2 ? scene::flowVolumeSlots / 2 : 2;
      std::shared_ptr<const scene::FlowVolume> explosions, fires, vapour;
      // What pushes the gas, for each simulation.
      std::array<std::vector<physics::FlowPush>, 3> pushes;
      if (p.push > 0 && shown)
        gatherPushes(state, frame, m_raster, m_raster.cameraValid() ? eye.data() : nullptr, seconds, metersPerUnitFlow,
                     upAxis, p.push, pushes);
      const auto scene = [&](SiteSet &sites, size_t kind) {
        auto out = sites.scene(p.collision);
        out.pushes = std::move(pushes[kind]);
        return out;
      };
      std::vector<std::function<void()>> steps; // with copies of all they need
      if (state.simulation) {
        std::vector<SiteRequest> wanted;
        for (const auto &e : blasts.explosions)
          wanted.push_back({e.handle, {e.position[0], e.position[1], e.position[2]}, e.radius});
        for (const auto &g : blasts.groups)
          wanted.push_back(request(g, 1.5f));
        state.sites.update(wanted, m_raster, state.bounds, frame.upAxis);
        if (!blasts.empty())
          explosions = state.simulation->newest();
        count(state.simulation->report());
        steps.push_back(
            [simulation = state.simulation.get(), blasts, flow, site = scene(state.sites, 0),
             buffers = shared(state.targets, !blasts.empty())] { simulation->step(blasts, flow, site, buffers); });
      }
      if (state.fires) {
        auto fire = flow;
        fire.phase = .5f; // (between the explosions')
        // A pyre burns in coarser cells than a campfire: the grid has to hold it.
        // (What is left of it keeps them: another size is another grid, and the
        // last flames and mist went out at once.)
        if (flames.empty())
          state.fireCells = 0, state.firesCrowded = 0;
        else if (!flames.sources.empty())
          state.fireCells = physics::flowKeptCells(
              physics::flowCells(physics::flowRoom(flames.sources, metersPerUnitFlow, frame.upAxis, p.fire.sourceScale,
                                                   .35f, 3),
                                 p.fire.cellSize, p.fire.maxBlocks, state.fireCells),
              state.fireCells, state.fires->report().activeBlocks, p.fire.maxBlocks, seconds, state.firesCrowded);
        fire.cellSize = state.fireCells > 0 ? state.fireCells : p.fire.cellSize;
        fire.stepsPerSecond = rate(flames);
        fire.maxBlocks = p.fire.maxBlocks;
        fire.coolingRate = p.fire.coolingRate;
        fire.buoyancy = p.fire.buoyancy;
        fire.vorticity = p.fire.vorticity;
        fire.turbulence = p.fire.turbulence;
        fire.fuelDarkening = p.fire.fuelDarkening;
        fire.turbulenceSize = .2f; // licks, not billows
        fire.turbulenceSmoke = .2f;
        fire.burnRate = p.fire.burnRate;
        fire.heatPerBurn = p.fire.heatPerBurn;
        fire.smokePerBurn = p.fire.smokePerBurn;
        fire.smokeFade = p.fire.smokeFade;
        fire.dustWeight = 0; // hot smoke: nothing in it settles
        fire.flameHeat = p.fire.heat;
        fire.flameFuel = p.fire.fuel;
        fire.flameScale = p.fire.sourceScale;
        fire.flameFlicker = p.fire.flicker;
        fire.temperatureScale = p.fire.glow * (1 - .17f * large);
        fire.temperatureContrast = p.fire.contrast + large;
        std::vector<SiteRequest> wanted;
        for (const auto &g : flames.groups)
          wanted.push_back(request(g, .75f));
        state.fireSites.update(wanted, m_raster, state.bounds, frame.upAxis);
        if (!flames.empty())
          fires = state.fires->newest();
        count(state.fires->report());
        steps.push_back(
            [simulation = state.fires.get(), flames, fire, site = scene(state.fireSites, 1),
             buffers = shared(state.fireTargets, !flames.empty())] { simulation->step(flames, fire, site, buffers); });
      }
      if (state.vapour) {
        auto steam = flow;
        steam.phase = .25f;
        if (vapours.empty())
          state.vapourCells = 0, state.vapourCrowded = 0;
        else if (!vapours.sources.empty())
          state.vapourCells = physics::flowKeptCells(
              physics::flowCells(physics::flowRoom(vapours.sources, metersPerUnitFlow, frame.upAxis, p.spriteScale, .4f,
                                                   .5f),
                                 p.vapour.cellSize, p.vapour.maxBlocks, state.vapourCells),
              state.vapourCells, state.vapour->report().activeBlocks, p.vapour.maxBlocks, seconds, state.vapourCrowded);
        steam.cellSize = state.vapourCells > 0 ? state.vapourCells : p.vapour.cellSize;
        steam.maxBlocks = p.vapour.maxBlocks;
        // (Soft and slow: fewer steps show only where something stirs it.)
        const bool stirred = !pushes[2].empty() || std::any_of(state.plumes.begin(), state.plumes.end(),
                                                               [](const auto &p) { return p.age < 1.5; });
        steam.stepsPerSecond = stirred ? rate(vapours) : std::min(p.stepsPerSecond, p.calmStepsPerSecond);
        steam.coolingRate = p.vapour.coolingRate;
        steam.buoyancy = p.vapour.buoyancy;
        steam.vorticity = p.vapour.vorticity;
        steam.turbulence = p.vapour.turbulence;
        steam.turbulenceSize = .5f;
        steam.turbulenceSmoke = 1;
        steam.smokeFade = p.vapour.fade;
        steam.smokeDensity = p.vapour.density;
        steam.vapourSmoke = p.vapour.smoke;
        steam.dustWeight = 0;
        steam.marked = true;
        steam.temperatureScale = steam.temperatureContrast = 1;
        steam.emission.scale = 0;
        steam.maxBoxes = std::min(flow.maxBoxes, 4u);
        std::vector<SiteRequest> wanted;
        for (const auto &g : vapours.groups)
          wanted.push_back(request(g, 1.f));
        state.vapourSites.update(wanted, m_raster, state.bounds, frame.upAxis);
        if (!vapours.empty())
          vapour = state.vapour->newest();
        count(state.vapour->report());
        steps.push_back([simulation = state.vapour.get(), vapours, steam, site = scene(state.vapourSites, 2),
                         buffers = shared(state.vapourTargets, !vapours.empty())] {
          simulation->step(vapours, steam, site, buffers);
        });
      }
      if (!steps.empty())
        state.steps.run([steps = std::move(steps)] {
          for (const auto &step : steps)
            step();
        });
      std::array volumes = {explosions, fires, vapour};
      if (volumes != state.volumes) {
        state.volumes = std::move(volumes);
        ++state.version;
      }
      render.volumes = state.volumes;
      render.version = state.version;
      state.blocks = report.activeBlocks;
      registry.report(report);
    }
    const auto offered = [&](const auto &simulation, const auto &starting, bool failed) {
      const bool ahead = p.warmStart && traced && registry.asked();
      return !failed && (simulation || (!ahead && !starting.valid()));
    };
    if (p.flowEnabled && offered(state.simulation, state.starting, state.failed))
      flags |= REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT;
    if ((flags & REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT) && p.fire.enabled &&
        offered(state.fires, state.firesStarting, state.firesFailed))
      flags |= REMIXAPI_PHYSICS_FLAME_SOURCES_EXT;
    if ((flags & REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT) && p.vapour.enabled &&
        offered(state.vapour, state.vapourStarting, state.vapourFailed))
      flags |= REMIXAPI_PHYSICS_VAPOUR_SOURCES_EXT;
    if ((flags & REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT) && p.push > 0)
      flags |= REMIXAPI_PHYSICS_PUSH_SOURCES_EXT;
#endif
    if (flags && traced)
      flags |= REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT;
    if (traced && p.flowEnabled && settings.trace.waterWaves)
      flags |= REMIXAPI_PHYSICS_WATER_SPLASHES_EXT;
    if (traced && p.flowEnabled && settings.trace.blood)
      flags |= REMIXAPI_PHYSICS_SPLATTERS_EXT | REMIXAPI_PHYSICS_SPLATTER_CANVASES_EXT;
    registry.setCapabilities(flags, p.maxExplosions);

    // The fires' light: a sphere light at each box's glow, or, before the
    // first volume has come back, at each new explosion (its expected flash).
    struct Glow {
      float centre[3], radius, radiance[3];
      float clearance = 0; // nothing nearer shadows it
    };
    std::vector<Glow> glows;
    const float metersPerUnit = std::max(settings.trace.sceneScale, 1e-6f);
    const bool anyLight =
        frame.flamesVisible ||
        std::any_of(frame.explosions.begin(), frame.explosions.end(),
                    [](const scene::Explosion &e) { return !(e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT); }) ||
        std::any_of(frame.sources.begin(), frame.sources.end(),
                    [](const scene::VolumeSource &v) { return v.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT; });
    if (anyLight && p.lightScale > 0) {
      for (const auto &volume : render.volumes)
        for (size_t i = 0; volume && i < volume->glows.size(); ++i) {
          const auto &g = volume->glows[i];
          if (g.power[0] + g.power[1] + g.power[2] <= 0)
            continue;
          // A sphere within the fire's spread: its light leaves from where most of it burns.
          const float radius = std::max(g.radius * .6f, p.cellSize / metersPerUnit);
          Glow glow{{g.centre[0], g.centre[1], g.centre[2]}, radius, {}};
          for (int c = 0; c < 3; ++c)
            glow.radiance[c] = sphereRadiance(g.power[c], radius * metersPerUnit) * p.lightScale;
          // A fire burns around what burns: its centre may be inside the
          // prop, which must not hide the light of the flames outside it.
          if (volume == render.volumes[1])
            glow.clearance = std::max(g.radius * 1.5f, radius);
          glows.push_back(glow);
        }
      for (const auto &e : frame.explosions) {
        if ((e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT) || e.age > .12)
          continue;
        bool covered = false;
        if (const auto &volume = render.volumes[0])
          for (const auto &b : volume->boxes)
            covered |= e.position[0] >= b.min[0] && e.position[0] <= b.max[0] && e.position[1] >= b.min[1] &&
                       e.position[1] <= b.max[1] && e.position[2] >= b.min[2] && e.position[2] <= b.max[2];
        if (covered)
          continue;
        // The flash: the emission table's hottest radiance over a sphere of a
        // third of the fireball, scaled by the energy.
        const float radius = e.radius * .35f;
        const auto &hot = render.emission.back();
        const float r = radius * metersPerUnit, volume = 4.18879f * r * r * r * .3f * e.energy;
        Glow glow{{e.position[0], e.position[1], e.position[2]}, radius, {}};
        for (int c = 0; c < 3; ++c)
          glow.radiance[c] = sphereRadiance(hot[c] * volume, r) * p.lightScale;
        glows.push_back(glow);
      }
    }
    if (glows.size() > state.lights.size())
      state.lights.resize(glows.size(), 0);
    for (size_t i = 0; i < state.lights.size(); ++i) {
      if (i >= glows.size()) {
        if (state.lights[i])
          m_raster.destroyLight(state.lights[i]);
        state.lights[i] = 0;
        continue;
      }
      const auto &g = glows[i];
      remixapi_LightInfoSphereEXT sphere{};
      sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
      sphere.position = {g.centre[0], g.centre[1], g.centre[2]};
      sphere.radius = g.radius;
      // Into fog, where there is any. Not into the cells that light the smoke
      // otherwise: it has its fire's light already (flow_volume.glsl), and the
      // cells' average would keep it glowing seconds after the fire.
      sphere.volumetricRadianceScale = settings.trace.volumetrics ? 1.f : 0.f;
      remixapi_LightInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.pNext = &sphere;
      remixapi_LightInfoShadowClearanceEXT clearance{};
      clearance.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SHADOW_CLEARANCE_EXT;
      clearance.distance = g.clearance;
      if (g.clearance > 0)
        sphere.pNext = &clearance;
      info.hash = 0x464c4f5700000000ull + i; // "FLOW"
      info.radiance = {g.radiance[0], g.radiance[1], g.radiance[2]};
      info.isDynamic = 1;
      try {
        if (!state.lights[i])
          m_raster.createLight(info, state.lights[i]);
        else
          m_raster.updateLight(state.lights[i], info);
        m_raster.drawLight(state.lights[i]);
      } catch (...) {
        state.lights[i] = 0;
      }
    }
    state.lights.resize(glows.size());
    m_raster.setFlowRender(std::move(render));
  }
} // namespace remix
