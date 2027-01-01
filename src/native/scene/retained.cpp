#include "scene/resources.h"
#include "scene/validation.h"
#include <remix/remix_native_ext.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

// Scene instances (remixapi_AddSceneInstancesEXT), "retained" here: a draw is
// validated and resolved once, when it is added or re-described, into ready
// Draw records kept in a dense table. drawRetained() then copies the visible
// records into the frame.
//
// Lifetime: an entry names its mesh and materials by handle. It holds the
// objects those handles resolved to, so a DestroyMesh/DestroyMaterial while it
// is registered never leaves a dangling reference. A destroyed or replaced mesh
// or material is marked retired; the entry resolves its handles again at the
// next replay. A mesh that is gone draws nothing until a mesh is created under
// the same hash again. A surface material that is gone falls back to the
// default material, a dead override to the mesh's own material.
//
// Identity: entries without an InstanceIdentityEXT get a stable instance id
// derived from their handle, so temporal history and the TLAS follow the
// object across frames. They are classified static; a placement change demotes
// the entry to dynamic until it has not moved for retainedSettleFrames replays.
//
// Persistent static set (setPersistentStatic): a replay leaves the records of
// static entries that staticTraceEligible accepts out of the draw list. The
// tracer keeps its own copy of them, told which handles changed (joined, left,
// or re-resolved). Changes made after a replay first write that replay's set
// into the draw list (freezeStatic), so a frame always traces what its replay
// drew; expandStatic does the same for consumers other than the tracer.
//
// What a replay costs. With the static set on, most entries are drawn as they
// were in the frame before. Such an entry is settled: counted in m_resting, its
// caller identity in m_settledIds, and not looked at again. An entry that draws
// nothing (hidden, say) is not looked at either. A replay goes through
// m_awake: what was added, changed, moved or shown, whose mesh or material was
// replaced (disturbUsers, through the list of those made from it), whose
// identity the host drew itself, and what has to be drawn or watched every
// frame. The result is that of a walk of the whole table in its order, which
// is still made where all may change: another set of mod materials, a rebased
// origin, a second replay in a frame, the limit of 65536 draws, the set off.
namespace remix {
  using namespace scene;
  using namespace scene::detail;

  namespace {
    constexpr uint64_t retainedIdSeed = 0x52657461696e6564ull; // "Retained"

    uint64_t retainedInstanceId(uint64_t handle) {
      const uint64_t id = hashBytes(&handle, sizeof(handle), retainedIdSeed);
      return id ? id : 1;
    }

    bool allFinite(const Matrix &m) {
      return std::all_of(m.begin(), m.end(), [](float v) { return std::isfinite(v); });
    }

    // DrawInstance validation (material override included); copies the borrowed
    // GPU instancing transforms so nothing refers to caller memory.
    void describeRetained(const remixapi_InstanceInfo &info, InstanceDescription &d, std::vector<Matrix> &locals) {
      describeInstance(info, d);
      if (!d.hidden) {
        if (d.instanced) {
          locals.resize(d.instanceCount);
          for (uint32_t i = 0; i < d.instanceCount; ++i)
            locals[i] = transform(d.instanceValues[i]);
        }
      }
      d.instanceValues = nullptr;
    }

    // Runtime identity for entries without a caller identity.
    void identify(RetainedInstance &e) {
      e.callerIdentity = e.description.hasIdentity;
      if (e.callerIdentity)
        return;
      e.description.instanceId = retainedInstanceId(e.handle);
      // A wound cut (remixapi_InstanceInfoWoundCutEXT) keeps it dynamic.
      e.description.classification =
          e.moving || e.description.wound ? REMIXAPI_INSTANCE_DYNAMIC_EXT : REMIXAPI_INSTANCE_STATIC_EXT;
      e.description.rasterVisible = true;
      e.description.traceIdentity = false;
    }
  } // namespace

  bool scene::staticTraceEligible(const std::vector<Draw> &records) {
    if (records.empty())
      return false;
    for (const auto &draw : records)
      if (draw.classification != REMIXAPI_INSTANCE_STATIC_EXT || !draw.traced() || draw.material->fps ||
          draw.scrolling() || draw.bones || draw.mesh->updateStream || draw.wound)
        return false;
    return true;
  }

  // Rebuilds the records. report: throw what DrawInstance would (create and
  // update); otherwise the caller catches and the entry draws nothing.
  void NativeResources::resolveRetained(RetainedInstance &e, bool report) {
    e.revision = ++m_revisions;
    e.resolution = ++m_resolutions;
    e.stale = false;
    e.resolvedModGeneration = m_modGeneration;
    e.staticEligible = e.staticEmissive = false;
    e.records.clear();
    e.resolved.clear();
    e.mesh.reset();
    e.surfaceCount = 0;
    e.watch = false;
    e.placed = true;
    const auto &d = e.description;
    if (d.hidden)
      return;
    const auto mesh = m_meshes.find(d.mesh);
    if (mesh == m_meshes.end()) {
      e.watch = true;
      return;
    }
    bool complete = true;
    auto override = overrideMaterial(d);
    if (d.materialOverride && !override)
      complete = false;
    const uint32_t count = e.instanceCount();
    const size_t surfaces = mesh->second->surfaces.size();
    if (uint64_t(count) * surfaces > 65536)
      throw invalid; // DrawInstance could never submit it either.
    m_modelScratch.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      auto &model = m_modelScratch[i];
      model = d.instanced ? multiply(d.model, e.locals[i]) : d.model;
      if (!allFinite(model)) {
        if (report)
          throw invalid;
        e.placed = false;
      }
    }
    std::vector<Draw> records;
    records.reserve(size_t(count) * surfaces);
    m_modSources.clear();
    std::vector<std::shared_ptr<Material>> resolved;
    complete &= buildDraws(d, mesh->second, m_modelScratch.data(), count, override, false, records, &resolved);
    if (override)
      resolved.push_back(std::move(override));
    std::sort(resolved.begin(), resolved.end());
    resolved.erase(std::unique(resolved.begin(), resolved.end()), resolved.end());
    e.records = std::move(records);
    e.resolved = std::move(resolved);
    e.mesh = mesh->second;
    e.mesh->retained = true;
    addUser(e.mesh.get(), e);
    for (const auto &material : e.resolved) {
      material->retained = true;
      addUser(material.get(), e);
    }
    std::sort(m_modSources.begin(), m_modSources.end());
    m_modSources.erase(std::unique(m_modSources.begin(), m_modSources.end()), m_modSources.end());
    for (const auto &material : m_modSources) {
      material->retained = true;
      addUser(material.get(), e);
    }
    m_modSources.clear();
    e.surfaceCount = uint32_t(surfaces);
    e.watch = !complete;
    e.staticEligible = staticTraceEligible(e.records);
    e.staticEmissive = std::any_of(e.records.begin(), e.records.end(), [](const Draw &draw) {
      const auto &emission = draw.material->emission;
      return draw.traced() && (emission[0] > 0 || emission[1] > 0 || emission[2] > 0);
    });
  }

  void NativeResources::addUser(const void *object, const RetainedInstance &e) {
    auto &users = m_users[object];
    if (users.entries.size() >= users.sweepAt) {
      std::erase_if(users.entries, [&](const auto &user) {
        const auto *entry = retained(user.first);
        return !entry || entry->resolution != user.second;
      });
      users.sweepAt = std::max<size_t>(32, users.entries.size() * 2);
    }
    users.entries.emplace_back(e.handle, e.resolution);
  }

  void NativeResources::disturbUsers(const void *object) {
    const auto found = m_users.find(object);
    if (found == m_users.end())
      return;
    for (const auto &[handle, resolution] : found->second.entries) {
      const auto at = m_retainedIndex.find(handle);
      if (at == m_retainedIndex.end())
        continue;
      auto &e = m_retained[at->second];
      if (e.resolution != resolution)
        continue;
      e.stale = true;
      wake(e);
    }
    m_users.erase(found);
  }

  void NativeResources::settle(RetainedInstance &e) {
    e.settled = true;
    ++m_resting.members;
    m_resting.draws += e.records.size();
    m_resting.emissive += e.staticEmissive;
    // (Every record of a member is traced: noteCut.)
    if (e.description.cutGroup)
      ++m_resting.cutGroups[e.description.cutGroup - 1];
    for (uint32_t bit = 0; e.description.cameraCull >> bit; ++bit)
      m_resting.cameraCull[bit] += e.description.cameraCull >> bit & 1;
    if (e.description.traceIdentity)
      m_settledIds[e.description.instanceId] = e.handle;
  }

  // Call before anything settle counted changes.
  void NativeResources::unsettle(RetainedInstance &e) {
    if (!e.settled)
      return;
    e.settled = false;
    --m_resting.members;
    m_resting.draws -= e.records.size();
    m_resting.emissive -= e.staticEmissive;
    if (e.description.cutGroup)
      --m_resting.cutGroups[e.description.cutGroup - 1];
    for (uint32_t bit = 0; e.description.cameraCull >> bit; ++bit)
      m_resting.cameraCull[bit] -= e.description.cameraCull >> bit & 1;
    if (e.description.traceIdentity) {
      m_settledIds.erase(e.description.instanceId);
      // This frame drew it: its identity stays taken until the next.
      if (m_retainedReplayed)
        m_frameIds.insert(e.description.instanceId);
    }
  }

  void NativeResources::wake(RetainedInstance &e) {
    unsettle(e);
    if (m_allAwake || e.awake)
      return;
    e.awake = true;
    // (Handles of entries destroyed since stay in it until the next replay.)
    if (m_awake.size() > 1024 && m_awake.size() > 2 * m_retained.size())
      std::erase_if(m_awake, [&](uint64_t handle) { return !m_retainedIndex.contains(handle); });
    m_awake.push_back(e.handle);
  }

  void NativeResources::wakeRetained() {
    if (m_allAwake)
      return;
    if (m_retainedReplayed)
      m_settledIds.forEach([&](uint64_t id, uint64_t) { m_frameIds.insert(id); });
    m_settledIds.clear();
    m_resting = {};
    m_awake.clear();
    for (auto &e : m_retained)
      e.settled = e.awake = false;
    m_allAwake = true;
  }

  void NativeResources::setRetainedWatch(RetainedInstance &e, bool watch) {
    if (e.watch != watch) {
      e.watch = watch;
      watch ? ++m_retainedWatch : --m_retainedWatch;
    }
  }

  void NativeResources::placeRetained(RetainedInstance &e) {
    e.revision = ++m_revisions;
    const uint32_t count = e.instanceCount();
    const bool resolved = e.records.size() == size_t(count) * e.surfaceCount;
    e.placed = true;
    for (uint32_t i = 0; i < count; ++i) {
      const Matrix model = e.description.instanced ? multiply(e.description.model, e.locals[i]) : e.description.model;
      e.placed &= allFinite(model);
      if (resolved)
        for (uint32_t s = 0; s < e.surfaceCount; ++s)
          e.records[size_t(i) * e.surfaceCount + s].model = model;
    }
  }

  void NativeResources::classifyRetained(RetainedInstance &e, uint32_t classification) {
    e.revision = ++m_revisions;
    e.description.classification = classification;
    for (auto &record : e.records)
      record.classification = classification;
    e.staticEligible = staticTraceEligible(e.records);
    e.staticEmissive = std::any_of(e.records.begin(), e.records.end(), [](const Draw &draw) {
      const auto &emission = draw.material->emission;
      return draw.traced() && (emission[0] > 0 || emission[1] > 0 || emission[2] > 0);
    });
  }

  // A moved static object leaves the static TLAS and SHARC's static geometry
  // signature alone while it moves: dynamic until it settles.
  void NativeResources::moveRetained(RetainedInstance &e) {
    if (e.callerIdentity)
      return;
    e.lastMove = m_retainedSerial;
    if (!e.moving) {
      e.moving = true;
      classifyRetained(e, REMIXAPI_INSTANCE_DYNAMIC_EXT);
    }
  }

  uint64_t NativeResources::createRetained(const remixapi_InstanceInfo &info) {
    if (!info.mesh)
      throw invalid;
    RetainedInstance e;
    describeRetained(info, e.description, e.locals);
    e.handle = m_nextRetained + 1;
    identify(e);
    resolveRetained(e, true);
    ++m_nextRetained;
    e.order = uint32_t(m_retained.size());
    m_retainedIndex[e.handle] = e.order;
    m_retainedWatch += e.watch;
    m_retained.push_back(std::move(e));
    wake(m_retained.back());
    return m_nextRetained;
  }

  void NativeResources::updateRetained(uint64_t handle, const remixapi_InstanceInfo &info) {
    if (!handle || !info.mesh)
      throw invalid;
    RetainedInstance next;
    describeRetained(info, next.description, next.locals);
    next.handle = handle;
    const auto found = m_retainedIndex.find(handle);
    RetainedInstance *current = found != m_retainedIndex.end() ? &m_retained[found->second] : nullptr;
    if (current) {
      // A re-description keeps visibility (and the motion state).
      next.visible = current->visible;
      next.moving = current->moving;
      next.lastMove = current->lastMove;
      // It stays in the static set until the next replay says otherwise.
      next.revision = current->revision;
      next.member = current->member;
      next.memberRevision = current->memberRevision;
      next.logged = current->logged;
      next.parked = current->parked;
      next.parkedSince = current->parkedSince;
      next.parkedDraws = current->parkedDraws;
      next.order = current->order;
    }
    identify(next);
    // New placements for the same instances are motion; a changed instance
    // count is new membership (streaming), which static geometry absorbs.
    if (current && !next.callerIdentity && !current->callerIdentity &&
        current->instanceCount() == next.instanceCount() &&
        (current->description.model != next.description.model || current->locals != next.locals)) {
      next.lastMove = m_retainedSerial;
      next.moving = true;
      next.description.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
    }
    resolveRetained(next, true);
    if (current) {
      freezeStatic();
      wake(*current);
      next.awake = current->awake;
      m_retainedWatch -= current->watch;
      *current = std::move(next);
      m_retainedWatch += current->watch;
      return;
    }
    // An unknown handle registers a new instance under it. The counter moves
    // past it so AddSceneInstancesEXT never hands it out.
    m_nextRetained = std::max(m_nextRetained, handle);
    next.order = uint32_t(m_retained.size());
    m_retainedIndex[handle] = next.order;
    m_retainedWatch += next.watch;
    m_retained.push_back(std::move(next));
    wake(m_retained.back());
  }

  void NativeResources::updateRetained(const remixapi_SceneInstanceChangeEXT *updates, uint32_t count) {
    if (!count)
      return;
    if (!updates)
      throw invalid;
    // Validate the whole batch before applying any of it.
    for (uint32_t i = 0; i < count; ++i) {
      if (!updates[i].instance)
        throw invalid;
      if (updates[i].fields & REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT)
        for (const auto &row : updates[i].transform.matrix)
          finite(row, 4);
    }
    freezeStatic();
    for (uint32_t i = 0; i < count; ++i) {
      const auto &update = updates[i];
      const auto found = m_retainedIndex.find(update.instance);
      if (found == m_retainedIndex.end())
        continue; // Unknown handles are ignored (an instance removed meanwhile).
      auto &e = m_retained[found->second];
      if (update.fields & REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT) {
        const Matrix model = transform(update.transform);
        if (model != e.description.model) {
          wake(e);
          e.description.model = model;
          placeRetained(e);
          moveRetained(e);
        }
      }
      if (const bool visible = update.visible != 0;
          update.fields & REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT && visible != e.visible) {
        wake(e);
        e.visible = visible;
      }
    }
  }

  void NativeResources::destroyRetained(const uint64_t *handles, uint32_t count) {
    if (!count)
      return;
    if (!handles)
      throw invalid;
    freezeStatic();
    for (uint32_t i = 0; i < count; ++i) {
      const auto found = m_retainedIndex.find(handles[i]);
      if (found == m_retainedIndex.end())
        continue; // Unknown or already destroyed.
      const uint32_t index = found->second;
      unsettle(m_retained[index]);
      m_retainedIndex.erase(found);
      m_retainedWatch -= m_retained[index].watch;
      if ((m_retained[index].member || m_retained[index].parked) && !m_retained[index].logged)
        m_staticChanges.push_back(handles[i]); // Leaves the static set.
      unpark(m_retained[index]);
      if (index + 1 != m_retained.size()) {
        auto &moved = m_retained[index] = std::move(m_retained.back());
        m_retainedIndex[moved.handle] = moved.order = index;
        if (moved.member || moved.parked)
          m_reordered.push_back(moved.handle);
      }
      m_retained.pop_back();
    }
  }

  // Whether the camera's cluster sees none of the entry's. The entry's
  // clusters are those its records' world bounds touch, found again when the
  // records or the partition change.
  bool NativeResources::retainedUnseen(RetainedInstance &e, const VisibilityPartition &partition, int32_t eye) {
    if (e.clustersRevision != e.revision || e.clustersPartition != partition.version) {
      e.clustersRevision = e.revision;
      e.clustersPartition = partition.version;
      e.clusterCount = 0;
      float low[3], high[3];
      std::fill_n(low, 3, std::numeric_limits<float>::max());
      std::fill_n(high, 3, std::numeric_limits<float>::lowest());
      bool bounded = true;
      for (const auto &draw : e.records) {
        // What the host said the camera does not see from clusters that cannot
        // see it (remixapi_InstanceInfoCameraCullingEXT VISIBILITY: a map's
        // 3D skybox geometry, in the map's space but seen from everywhere,
        // does not say so), where the mesh's own positions are drawn in the
        // world camera's space.
        if (!(draw.cameraCull & REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT) ||
            draw.camera != REMIXAPI_CAMERA_TYPE_WORLD || draw.ui || draw.viewModel || draw.spriteFlags ||
            draw.backdrop || draw.bones || draw.surface->bonesPerVertex || draw.surface->vertices.empty()) {
          bounded = false;
          break;
        }
        float lo[3], hi[3];
        std::fill_n(lo, 3, std::numeric_limits<float>::max());
        std::fill_n(hi, 3, std::numeric_limits<float>::lowest());
        for (const auto &vertex : draw.surface->vertices)
          for (int c = 0; c < 3; ++c) {
            lo[c] = std::min(lo[c], vertex.position[c]);
            hi[c] = std::max(hi[c], vertex.position[c]);
          }
        const auto &m = draw.model;
        for (int corner = 0; corner < 8; ++corner) {
          const float p[3] = {corner & 1 ? hi[0] : lo[0], corner & 2 ? hi[1] : lo[1], corner & 4 ? hi[2] : lo[2]};
          for (int c = 0; c < 3; ++c) {
            const float world = m[c] * p[0] + m[4 + c] * p[1] + m[8 + c] * p[2] + m[12 + c];
            low[c] = std::min(low[c], world);
            high[c] = std::max(high[c], world);
          }
        }
      }
      // A wall lies in the planes that part its leaves: its own box touches
      // the space in front of it by rounding alone, and without it the wall is
      // in the clusters behind it only. One unit more on every side.
      for (int c = 0; c < 3; ++c) {
        low[c] -= 1;
        high[c] += 1;
      }
      e.clustersAll = !bounded || e.records.empty() ||
                      !partition.boxClusters(low, high, m_clusterScratch, RetainedInstance::maxClusters) ||
                      m_clusterScratch.empty();
      if (!e.clustersAll) {
        e.clusterCount = uint32_t(m_clusterScratch.size());
        std::copy(m_clusterScratch.begin(), m_clusterScratch.end(), e.clusters.begin());
      }
    }
    if (e.clustersAll)
      return false;
    for (uint32_t i = 0; i < e.clusterCount; ++i)
      if (partition.visible(eye, e.clusters[i]))
        return false;
    return true;
  }

  // Brings an entry up to date: what it is resolved from, and whether it still
  // moves. True: its clusters are out of the camera's sight (it draws nothing).
  bool NativeResources::refreshRetained(RetainedInstance &e, RetainedReplay &replay) {
    // Unseen from the camera's cluster: left out, and not resolved again for
    // retired objects until it is seen.
    const bool unseen = replay.eyeCluster >= 0 && e.visible && e.placed && !e.records.empty() && !e.description.halo &&
                        !e.description.maskSource && !replay.modsChanged && !(replay.resourcesChanged && e.watch) &&
                        retainedUnseen(e, *replay.partition, replay.eyeCluster);
    if (replay.modsChanged || (replay.resourcesChanged && e.watch) || (e.stale && !unseen)) {
      const bool watch = e.watch;
      // Mod loading is global, but the retained dependency is local. A newly
      // requested weapon material must not invalidate unchanged world draws.
      const bool compare = !watch;
      const auto previousRevision = e.revision;
      const auto previousMesh = compare ? e.mesh : nullptr;
      const auto previousMaterials = compare ? e.resolved : std::vector<std::shared_ptr<Material>>{};
      std::vector<std::shared_ptr<Material>> previousShading;
      if (compare)
        for (const auto &draw : e.records)
          previousShading.push_back(draw.material);
      try {
        resolveRetained(e, false);
        if (compare && !e.watch && e.mesh == previousMesh && e.resolved == previousMaterials &&
            previousShading.size() == e.records.size() &&
            std::equal(previousShading.begin(), previousShading.end(), e.records.begin(),
                       [](const auto &material, const Draw &draw) { return material == draw.material; }))
          e.revision = previousRevision;
      } catch (...) {
        e.records.clear();
        e.resolved.clear();
        e.mesh.reset();
        e.watch = true;
      }
      const bool now = e.watch;
      e.watch = watch;
      setRetainedWatch(e, now);
      ++replay.stats.resolved;
    }
    if (e.moving && m_retainedSerial - e.lastMove >= retainedSettleFrames) {
      e.moving = false;
      if (!e.description.wound)
        classifyRetained(e, REMIXAPI_INSTANCE_STATIC_EXT);
    }
    return unseen;
  }

  // Draws an entry brought up to date. True: the next replay need not look at
  // it, unless something wakes it.
  bool NativeResources::replayRetained(RetainedInstance &e, bool unseen, RetainedReplay &replay) {
    auto &stats = replay.stats;
    const float *origin = replay.rebase ? replay.origin : nullptr;
    ++stats.visited;
    const auto out = [&](bool rests) {
      leaveStatic(e);
      return rests;
    };
    stats.moving += e.moving;
    if (!e.visible || !e.placed || e.records.empty()) {
      const bool rests = !e.moving && !e.watch && !e.stale;
      if (!e.visible && e.placed && e.staticEligible && replay.persistent && (e.member || e.parked)) {
        parkStatic(e);
        return rests;
      }
      return out(rests);
    }
    if (e.description.halo) {
      // A halo source: into its halo group, never the scene or the static set.
      appendHalo(e.description.haloParameters, std::vector<Draw>(e.records), origin);
      return out(false);
    }
    if (e.description.maskSource) {
      appendMask(e.description.maskParameters, std::vector<Draw>(e.records), origin);
      return out(false);
    }
    if (unseen) {
      ++stats.unseen;
      return out(false);
    }
    stats.unrestricted += replay.eyeCluster >= 0 && e.clustersAll;
    if (pendingDrawCount() + e.records.size() > 65536) {
      ++stats.overCapacity; // DrawInstance's per-frame limit.
      return out(false);
    }
    if (e.description.traceIdentity) {
      // One draw a frame has a caller identity: the first in table order.
      if (const auto held = m_settledIds.find(e.description.instanceId); held != m_settledIds.end()) {
        auto &other = m_retained[m_retainedIndex.find(held->second)->second];
        if (other.order < e.order)
          return out(false);
        m_staticDraws -= other.records.size();
        wake(other);
        leaveStatic(other);
      }
      if (!m_frameIds.insert(e.description.instanceId))
        return out(false);
    }
    if (replay.persistent && e.staticEligible) {
      joinStatic(e);
      m_staticDraws += e.records.size();
      if (!e.watch && !e.moving) {
        settle(e);
        return true;
      }
      ++stats.appended;
      noteCut(e.description, e.records);
      m_staticEmissive += e.staticEmissive;
      ++stats.staticMembers;
      stats.staticDraws += e.records.size();
      return false;
    }
    ++stats.appended;
    noteCut(e.description, e.records);
    const size_t first = m_draws.size();
    if (replay.persistent)
      m_looseDraws.emplace_back(first, e.order);
    if (m_hiddenTextures.empty()) {
      m_draws.insert(m_draws.end(), e.records.begin(), e.records.end());
    } else {
      for (auto rec : e.records) {
        applyDrawHidden(rec);
        m_draws.push_back(std::move(rec));
      }
    }
    if (origin)
      for (size_t i = first; i < m_draws.size(); ++i)
        for (int c = 0; c < 3; ++c)
          m_draws[i].model[12 + c] -= origin[c];
    return out(false);
  }

  void NativeResources::drawRetained(const float *sceneOrigin) {
    RetainedReplay replay;
    if (sceneOrigin) {
      finite(sceneOrigin, 3);
      std::copy_n(sceneOrigin, 3, replay.origin);
    }
    const auto &origin = replay.origin;
    replay.rebase = origin[0] != 0 || origin[1] != 0 || origin[2] != 0;
    // A second replay in one frame: the first one's static set joins the draw
    // list, and this one proceeds as usual.
    freezeStatic();
    // Rebased replays move every record: they bypass the static set.
    replay.persistent = m_staticEnabled && !replay.rebase;
    ++m_retainedSerial;
    auto &stats = replay.stats;
    replay.modsChanged = m_modGeneration != m_retainedModGeneration;
    replay.resourcesChanged = m_resourceGeneration != m_retainedResourceGeneration && m_retainedWatch;
    m_retainedModGeneration = m_modGeneration;
    m_retainedResourceGeneration = m_resourceGeneration;
    const size_t changes = m_staticChanges.size();
    // Visibility culling: the cluster of the world camera as the host set it
    // (-1: none, or outside the world, where everything is drawn).
    if (m_retainedCull && !replay.persistent && !replay.rebase && m_cameraValid[REMIXAPI_CAMERA_TYPE_WORLD] &&
        m_visibilityPartition && m_visibilityPartition->closed && m_visibilityPartition->clusterCount) {
      const auto &view = m_authoredViews[REMIXAPI_CAMERA_TYPE_WORLD];
      float eye[3];
      for (int c = 0; c < 3; ++c)
        eye[c] = -(view[c * 4] * view[12] + view[c * 4 + 1] * view[13] + view[c * 4 + 2] * view[14]);
      if (std::isfinite(eye[0]) && std::isfinite(eye[1]) && std::isfinite(eye[2])) {
        replay.partition = m_visibilityPartition.get();
        replay.eyeCluster = replay.partition->cluster(eye);
      }
    }
    stats.culling = replay.eyeCluster >= 0;

    if (!replay.persistent || replay.modsChanged || m_retainedReplayed)
      wakeRetained();
    IdSet hostIds;
    if (m_retainedValidation && replay.persistent)
      hostIds = m_frameIds;
    const size_t hostDraws = m_draws.size();
    if (!m_allAwake) {
      // Only those awake, in table order.
      m_visit.clear();
      for (const uint64_t handle : m_awake)
        if (const auto found = m_retainedIndex.find(handle); found != m_retainedIndex.end())
          m_visit.push_back(found->second);
      m_awake.clear();
      std::sort(m_visit.begin(), m_visit.end());
      m_visit.erase(std::unique(m_visit.begin(), m_visit.end()), m_visit.end());
      size_t draws = hostDraws + m_resting.draws;
      for (const uint32_t index : m_visit) {
        auto &e = m_retained[index];
        e.awake = false;
        refreshRetained(e, replay);
        draws += e.records.size();
      }
      // Near the limit it matters who comes first: all of them, in order.
      if (draws > 65536)
        wakeRetained();
    }
    const bool whole = m_allAwake;
    m_replayed.first = hostDraws;
    m_staticDraws = m_resting.draws;
    if (whole) {
      ++m_wholeWalks;
      // From here on m_awake is kept, if entries can settle at all.
      m_allAwake = !replay.persistent;
      for (auto &e : m_retained) {
        const bool unseen = refreshRetained(e, replay);
        if (!replayRetained(e, unseen, replay))
          wake(e);
      }
    } else {
      for (const uint32_t index : m_visit)
        if (auto &e = m_retained[index]; !replayRetained(e, false, replay))
          wake(e);
    }
    dropParked();
    m_replayed.second = m_draws.size();
    // The settled ones, those of this replay included.
    m_staticEmissive += m_resting.emissive;
    stats.staticMembers += m_resting.members;
    stats.staticDraws += m_resting.draws;
    for (uint32_t bit = 0; bit < m_resting.cutGroups.size(); ++bit)
      m_cutGroups |= uint32_t(m_resting.cutGroups[bit] != 0) << bit;
    for (uint32_t bit = 0; bit < m_resting.cameraCull.size(); ++bit)
      m_cameraCull |= uint32_t(m_resting.cameraCull[bit] != 0) << bit;
    m_retainedReplayed = true;
    m_staticDrawn = replay.persistent;
    stats.registered = m_retained.size();
    stats.appended += m_resting.members;
    stats.draws = stats.staticDraws + (m_draws.size() - hostDraws);
    stats.staticChanges = m_staticChanges.size() - changes;
    stats.parked = m_parkedCount;
    stats.parkedDraws = m_parkedDraws;
    stats.parkedDropped = m_parkedDropped;
    if (m_retainedValidation && replay.persistent)
      validateReplay(hostIds, hostDraws, replay);
    stats.wholeWalks = m_wholeWalks;
    stats.validations = m_replayValidations;
    stats.mismatches = m_replayMismatches;
    m_retainedStats = stats;
  }

  // The replay just made against a walk of the whole table in its order: what
  // is drawn, through the set or not, from current objects, and the sums.
  void NativeResources::validateReplay(const IdSet &hostIds, size_t hostDraws, const RetainedReplay &replay) {
    const char *wrong = nullptr;
    const auto expect = [&](bool right, const char *what) {
      if (!right && !wrong)
        wrong = what;
    };
    IdSet ids = hostIds;
    RestingRetained resting;
    size_t pending = hostDraws, loose = 0, position = hostDraws, emissive = 0, settledIds = 0;
    size_t parked = 0, parkedDraws = 0;
    std::unordered_set<uint64_t> awake(m_awake.begin(), m_awake.end());
    for (const auto &e : m_retained) {
      const auto &d = e.description;
      expect(!e.stale || awake.contains(e.handle), "an entry made from a replaced object rests");
      expect(e.settled || awake.contains(e.handle) || !e.visible || !e.placed || e.records.empty(),
             "an entry that draws is not looked at");
      bool drawn = e.visible && e.placed && !e.records.empty() && !d.halo && !d.maskSource;
      if (drawn && !e.watch) {
        const auto mesh = m_meshes.find(d.mesh);
        expect(mesh != m_meshes.end() && mesh->second == e.mesh, "an entry draws a mesh its handle no longer names");
        for (const auto &material : e.resolved)
          expect(!material->retired, "an entry draws a material its handle no longer names");
      }
      drawn = drawn && pending + e.records.size() <= 65536 && (!d.traceIdentity || ids.insert(d.instanceId));
      const bool member = drawn && e.staticEligible;
      expect(e.member == member,
             member ? "an entry is missing from the static set" : "an entry stays in the static set");
      expect(!e.parked || (!e.member && !e.visible), "an entry that is drawn is parked");
      parked += e.parked;
      parkedDraws += e.parked ? e.records.size() : 0;
      expect(!e.settled || e.member, "a settled entry is no member");
      if (!drawn)
        continue;
      pending += e.records.size();
      if (!member) {
        expect(loose < m_looseDraws.size() && m_looseDraws[loose] == std::pair(position, e.order),
               "an entry's draws are missing or out of order");
        ++loose;
        position += e.records.size();
        continue;
      }
      expect(e.memberRevision == e.revision, "a member's records changed untold");
      emissive += e.staticEmissive;
      if (!e.settled)
        continue;
      ++resting.members;
      resting.draws += e.records.size();
      resting.emissive += e.staticEmissive;
      if (d.cutGroup)
        ++resting.cutGroups[d.cutGroup - 1];
      for (uint32_t bit = 0; bit < 8; ++bit)
        resting.cameraCull[bit] += d.cameraCull >> bit & 1;
      if (d.traceIdentity) {
        const auto held = m_settledIds.find(d.instanceId);
        expect(held != m_settledIds.end() && held->second == e.handle, "a settled entry's identity is not held");
        ++settledIds;
      }
    }
    expect(parked == m_parkedCount && parkedDraws == m_parkedDraws, "the parked entries are added up wrong");
    expect(resting == m_resting && settledIds == m_settledIds.size(), "the settled entries are added up wrong");
    expect(pending == pendingDrawCount() && emissive == m_staticEmissive && loose == m_looseDraws.size() &&
               pending - hostDraws == replay.stats.draws,
           "the frame's draws are counted wrong");
    ++m_replayValidations;
    if (wrong && ++m_replayMismatches <= 8)
      std::fprintf(stderr, "Scene instances: a replay differs from a walk of all of them: %s (replay %llu)\n", wrong,
                   static_cast<unsigned long long>(m_retainedSerial));
  }

  void NativeResources::logStatic(RetainedInstance &e) {
    if (!e.logged) {
      e.logged = true;
      m_staticChanges.push_back(e.handle);
    }
  }

  void NativeResources::joinStatic(RetainedInstance &e) {
    if (!e.member || e.memberRevision != e.revision)
      logStatic(e);
    unpark(e);
    e.member = true;
    e.memberRevision = e.revision;
  }

  void NativeResources::leaveStatic(RetainedInstance &e) {
    if (e.member || e.parked) {
      logStatic(e);
      unpark(e);
      e.member = false;
    }
  }

  // Hidden: out of the set, but the consumer keeps what it made of it. A game
  // that draws another set of its own pieces after a camera jump hides and
  // shows whole streets in one frame, the same ones again and again.
  void NativeResources::parkStatic(RetainedInstance &e) {
    if (e.member || e.memberRevision != e.revision)
      logStatic(e); // (Changed while hidden: made again, hidden.)
    if (e.parked)
      m_parkedDraws -= e.parkedDraws;
    else {
      e.parkedSince = m_retainedSerial;
      m_parked.emplace_back(e.handle, e.parkedSince);
      ++m_parkedCount;
    }
    e.parkedDraws = uint32_t(e.records.size());
    m_parkedDraws += e.parkedDraws;
    e.parked = true;
    e.member = false;
    e.memberRevision = e.revision;
  }

  void NativeResources::unpark(RetainedInstance &e) {
    if (!e.parked)
      return;
    e.parked = false;
    --m_parkedCount;
    m_parkedDraws -= e.parkedDraws;
  }

  // Gives up those hidden for long, or the longest hidden ones where there are
  // too many: a part a replay, as their consumer has work with each.
  void NativeResources::dropParked() {
    const auto stands = [&](const std::pair<uint64_t, uint64_t> &one) {
      const auto *found = m_retainedIndex.find(one.first);
      return found && m_retained[found->second].parked && m_retained[found->second].parkedSince == one.second;
    };
    if (m_parked.size() > 4096 + 4 * m_parkedCount) {
      // Mostly what was shown again since (a host that blinks).
      m_parked.erase(m_parked.begin(), m_parked.begin() + m_parkedFirst);
      m_parkedFirst = 0;
      std::erase_if(m_parked, [&](const auto &one) { return !stands(one); });
    }
    size_t left = 512;
    for (; m_parkedFirst < m_parked.size(); ++m_parkedFirst) {
      const auto [handle, since] = m_parked[m_parkedFirst];
      if (!stands(m_parked[m_parkedFirst]))
        continue; // Shown or destroyed since.
      if (m_retainedSerial - since <= m_parkedReplays && m_parkedDraws <= m_parkedMost)
        break;
      if (!left--)
        break;
      leaveStatic(m_retained[m_retainedIndex.find(handle)->second]);
      ++m_parkedDropped;
    }
  }

  void NativeResources::setPersistentStatic(bool enabled) {
    if (enabled == m_staticEnabled)
      return;
    freezeStatic();
    wakeRetained();
    m_staticEnabled = enabled;
    ++m_staticEpoch;
    m_staticChanges.clear();
    m_reordered.clear();
    for (auto &e : m_retained)
      e.member = e.logged = e.parked = false;
    m_parked.clear();
    m_parkedCount = m_parkedDraws = m_parkedFirst = 0;
  }

  void NativeResources::takeStaticChanges(std::vector<uint64_t> &out) {
    out.clear();
    std::swap(out, m_staticChanges);
    for (const uint64_t handle : out)
      if (const auto found = m_retainedIndex.find(handle); found != m_retainedIndex.end())
        m_retained[found->second].logged = false;
    if (!m_replicaChanges.empty())
      m_replicaChanges.clear();
  }

  bool NativeResources::applyViewModel(float scale) {
    constexpr uint32_t world = REMIXAPI_CAMERA_TYPE_WORLD, viewModel = REMIXAPI_CAMERA_TYPE_VIEW_MODEL;
    if (!m_cameraValid[world] || !m_cameraValid[viewModel] ||
        std::none_of(m_draws.begin(), m_draws.end(), [](const scene::Draw &d) { return d.camera == viewModel; }))
      return false;
    const auto &worldProjection = m_projections[world];
    auto projection = m_projections[viewModel];
    // Perspective cameras only (w = view-space depth).
    if (std::abs(worldProjection[15]) > 1e-6f || std::abs(projection[15]) > 1e-6f)
      return false;
    // The view model's field of view with the world camera's depth range
    // (its own near and far planes would scale it: dxvk-remix's correction).
    projection[10] = worldProjection[10];
    projection[11] = worldProjection[11];
    projection[14] = worldProjection[14];
    // world position = inverse(world view) inverse(world projection) x
    // view-model projection x shrink x view-model view x position.
    // In double precision: the views' translations (the eye, far from the
    // origin) nearly cancel, and the view model is a few units from the eye,
    // where single precision's error of the cancelled terms moves it by
    // pixels from frame to frame as the camera moves (a jittering gun).
    using Double = std::array<double, 16>; // column-major, as scene::Matrix
    const auto widen = [](const scene::Matrix &m) {
      Double d;
      std::copy(m.begin(), m.end(), d.begin());
      return d;
    };
    const auto product = [](const Double &a, const Double &b) {
      Double out{};
      for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
          double sum = 0;
          for (int k = 0; k < 4; ++k)
            sum += a[k * 4 + r] * b[c * 4 + k];
          out[c * 4 + r] = sum;
        }
      return out;
    };
    const auto invert = [](const Double &m, Double &out) { // Gauss-Jordan, partial pivoting
      double a[4][8];
      for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
          a[r][c] = m[c * 4 + r];
          a[r][c + 4] = r == c;
        }
      for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
          if (std::abs(a[r][c]) > std::abs(a[pivot][c]))
            pivot = r;
        if (std::abs(a[pivot][c]) < 1e-300)
          return false;
        std::swap(a[c], a[pivot]);
        const double inverse = 1 / a[c][c];
        for (double &v : a[c])
          v *= inverse;
        for (int r = 0; r < 4; ++r)
          if (r != c) {
            const double f = a[r][c];
            for (int k = 0; k < 8; ++k)
              a[r][k] -= f * a[c][k];
          }
      }
      for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
          out[c * 4 + r] = a[r][c + 4];
      return true;
    };
    Double shrink{};
    shrink[0] = shrink[5] = shrink[10] = scale;
    shrink[15] = 1;
    Double inverseView, inverseProjection;
    if (!invert(widen(m_authoredViews[world]), inverseView) || !invert(widen(worldProjection), inverseProjection))
      return false;
    const auto correction =
        product(inverseView, product(inverseProjection,
                                     product(widen(projection), product(shrink, widen(m_authoredViews[viewModel])))));
    if (!std::all_of(correction.begin(), correction.end(), [](double v) { return std::isfinite(v); }))
      return false;
    // Traced now, its identity must be unique, which DrawInstance does not ask
    // of a view-model-camera draw: a repeated one takes a frame's own.
    scene::IdSet seen;
    bool repeated = false;
    for (auto &draw : m_draws)
      if (draw.camera == viewModel && !draw.viewModel) {
        if (!draw.surfaceIndex && !draw.instanceIndex)
          repeated = draw.instanceId && (identityTaken(draw.instanceId) || !seen.insert(draw.instanceId));
        if (repeated)
          draw.instanceId = 0;
        const auto model = product(correction, widen(draw.model));
        std::copy(model.begin(), model.end(), draw.model.begin());
        draw.camera = world;
        draw.viewModel = true;
        // Traced now: its mask group cuts (a scope's body around the lens) and
        // its camera culling applies, which DrawInstance (noteCut) could not
        // know while it was a view-model-camera draw.
        if (draw.traced()) {
          if (draw.cutGroup)
            m_cutGroups |= 1u << (draw.cutGroup - 1);
          m_cameraCull |= draw.cameraCull;
        }
      }
    // Its rasterized parts (mask silhouettes, overlays such as a scope's
    // picture) and the frame's raster depth use the world camera, whose near
    // plane would clip what reaches nearer (an eyepiece when aiming): the
    // near plane moves in to the view model's own, shrunk, for this frame.
    // A D3D-style projection (clip z = p10 z + p14, w = z): near = -p14 / p10.
    auto &p = m_projections[world];
    const float vmNear = -m_projections[viewModel][14] / m_projections[viewModel][10];
    const float worldNear = -p[14] / p[10], nearPlane = vmNear * scale;
    if (p[10] > 0 && p[11] > 0 && m_projections[viewModel][10] > 0 && std::isfinite(nearPlane) && nearPlane > 0 &&
        nearPlane < worldNear) {
      if (std::abs(1 - p[10]) > 1e-6f) {
        const float farPlane = p[14] / (1 - p[10]); // finite far plane: kept
        p[10] = farPlane / (farPlane - nearPlane);
      }
      p[14] = -nearPlane * p[10];
      m_cameras[world] = scene::multiply(p, m_views[world]);
      for (int c = 0; c < 4; ++c) {
        double value = 0;
        for (int k = 0; k < 4; ++k)
          value += (double(p[k * 4 + 3]) - p[k * 4 + 2]) * m_views[world][c * 4 + k];
        m_reverseDepth[world][c] = float(value);
      }
    }
    return true;
  }

  void NativeResources::expandStatic() {
    if (!m_staticDrawn)
      return;
    // The members in the order they draw: the table's, or, in a replica, that
    // of the table it follows.
    std::vector<const RetainedInstance *> members;
    for (const auto &entry : m_retained)
      if (entry.member)
        members.push_back(&entry);
    if (m_replica)
      std::sort(members.begin(), members.end(), [](const auto *a, const auto *b) { return a->order < b->order; });
    std::vector<Draw> merged;
    merged.reserve(m_draws.size() + m_staticDraws);
    size_t next = 0, loose = 0;
    const auto take = [&](size_t end) {
      merged.insert(merged.end(), std::make_move_iterator(m_draws.begin() + next),
                    std::make_move_iterator(m_draws.begin() + end));
      next = end;
    };
    take(m_replayed.first);
    for (const auto *member : members) {
      while (loose < m_looseDraws.size() && m_looseDraws[loose].second < member->order)
        ++loose;
      take(loose < m_looseDraws.size() ? m_looseDraws[loose].first : m_replayed.second);
      const auto &records = member->records;
      if (m_hiddenTextures.empty()) {
        merged.insert(merged.end(), records.begin(), records.end());
      } else {
        for (auto r : records) {
          applyDrawHidden(r);
          merged.push_back(std::move(r));
        }
      }
    }
    take(m_draws.size());
    m_draws = std::move(merged);
    m_staticDrawn = false;
    m_staticDraws = m_staticEmissive = 0;
    m_looseDraws.clear();
    m_replayed = {};
  }
} // namespace remix
