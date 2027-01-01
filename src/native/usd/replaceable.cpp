// Scene instances that mods may replace: usd/replaceable.h.
#include "usd/replaceable.h"
#include "scene/resources.h"
#include "scene/validation.h"
#include "usd/mods.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace remix::usd {
  namespace {
    struct Header {
      remixapi_StructType sType;
      const void *pNext;
    };

    void show(NativeResources &resources, uint64_t handle, bool visible) {
      remixapi_SceneInstanceChangeEXT change{};
      change.instance = handle;
      change.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
      change.visible = visible;
      resources.updateRetained(&change, 1);
    }
  } // namespace

  bool SceneReplacements::Replaceable::named() const {
    const uint64_t key = replacement.meshHash ? replacement.meshHash : uint64_t(reinterpret_cast<uintptr_t>(info.mesh));
    return modNamesMesh(key, hasKeys ? keyValues.data() : nullptr, hasKeys ? keys.count : 0);
  }

  std::unique_ptr<SceneReplacements::Replaceable> SceneReplacements::copy(const remixapi_InstanceInfo &info) {
    if (!scene::extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_REPLACEMENT_HASH_EXT))
      return nullptr;
    auto r = std::make_unique<Replaceable>();
    r->info = info;
    for (const auto *at = static_cast<const Header *>(info.pNext); at; at = static_cast<const Header *>(at->pNext)) {
      const auto type = at->sType;
      if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT) {
        r->identity = *reinterpret_cast<const remixapi_InstanceIdentityEXT *>(at);
        r->hasIdentity = true;
      } else if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_REPLACEMENT_HASH_EXT) {
        r->replacement = *reinterpret_cast<const remixapi_InstanceInfoReplacementHashEXT *>(at);
      } else if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_REPLACEMENT_KEYS_EXT) {
        r->keys = *reinterpret_cast<const remixapi_InstanceReplacementKeysEXT *>(at);
        if (r->keys.count > r->keyValues.size() || (r->keys.count && !r->keys.keys))
          return nullptr;
        std::copy_n(r->keys.keys, r->keys.count, r->keyValues.begin());
        r->hasKeys = true;
      } else if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT) {
        r->blend = *reinterpret_cast<const remixapi_InstanceInfoBlendEXT *>(at);
        r->hasBlend = true;
      } else if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_CULLING_EXT) {
        r->culling = *reinterpret_cast<const remixapi_InstanceInfoCameraCullingEXT *>(at);
        r->hasCulling = true;
      } else if (type == REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_EXT) {
        r->material = *reinterpret_cast<const remixapi_InstanceInfoMaterialEXT *>(at);
        r->hasMaterial = true;
      } else {
        return nullptr;
      }
    }
    return r;
  }

  // The description with its structures chained again, from the copies.
  remixapi_InstanceInfo SceneReplacements::Replaceable::described() {
    const void *next = nullptr;
    const auto chain = [&](auto &structure, bool present) {
      if (present) {
        std::memcpy(&structure.pNext, &next, sizeof(next));
        next = &structure;
      }
    };
    chain(material, hasMaterial);
    chain(blend, hasBlend);
    chain(culling, hasCulling);
    keys.keys = keyValues.data();
    chain(keys, hasKeys);
    chain(replacement, true);
    chain(identity, hasIdentity);
    auto result = info;
    std::memcpy(&result.pNext, &next, sizeof(next));
    return result;
  }

  void SceneReplacements::describe(NativeResources &resources, uint64_t handle, const remixapi_InstanceInfo &info) {
    // Its visibility stays: the host's, until the next draw asks the mods.
    bool visible = true;
    if (const auto found = instances_.find(handle); found != instances_.end()) {
      visible = found->second->visible;
      if (found->second->held)
        releaseHeld(handle);
      if (found->second->replaced)
        show(resources, handle, visible);
      instances_.erase(found);
      offered_.erase(handle);
    }
    auto kept = copy(info);
    if (!kept)
      return;
    kept->visible = visible;
    // (A set of mods not looked at yet is looked at whole, at the next draw.)
    if (visible && generation_ == modMeshGeneration() && kept->named())
      offered_.insert(handle);
    instances_[handle] = std::move(kept);
  }

  void SceneReplacements::change(NativeResources &resources, const remixapi_SceneInstanceChangeEXT *changes,
                                 uint32_t count) {
    if (!changes || instances_.empty()) {
      resources.updateRetained(changes, count);
      return;
    }
    // A replaced instance takes the change and stays hidden.
    std::vector<remixapi_SceneInstanceChangeEXT> applied(changes, changes + count);
    for (auto &change : applied)
      if (const auto found = instances_.find(change.instance); found != instances_.end())
        if (change.fields & REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT && found->second->replaced)
          change.visible = 0;
    resources.updateRetained(applied.data(), count); // (Refused, nothing of it applies.)
    for (uint32_t i = 0; i < count; ++i) {
      const auto &change = changes[i];
      const auto found = instances_.find(change.instance);
      if (found == instances_.end())
        continue;
      auto &kept = *found->second;
      bool changed = false;
      if (change.fields & REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT) {
        changed = std::memcmp(&kept.info.transform, &change.transform, sizeof(change.transform)) != 0;
        kept.info.transform = change.transform;
      }
      if (change.fields & REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT) {
        changed |= kept.visible != (change.visible != 0);
        kept.visible = change.visible != 0;
      }
      if (!changed)
        continue;
      if (std::exchange(kept.held, false)) {
        releaseHeld(change.instance);
        offered_.insert(change.instance);
      } else if (kept.visible && generation_ == modMeshGeneration() && kept.named())
        offered_.insert(change.instance);
    }
  }

  void SceneReplacements::remove(uint64_t handle) {
    const auto found = instances_.find(handle);
    if (found == instances_.end())
      return;
    if (found->second->held)
      releaseHeld(handle);
    instances_.erase(found);
    offered_.erase(handle);
  }

  void SceneReplacements::offer(NativeResources &resources, const float *origin, uint64_t handle, Replaceable &kept) {
    bool replaced = false;
    Offer offer{handle};
    if (kept.visible) {
      auto info = kept.described();
      if (origin)
        for (int row = 0; row < 3; ++row)
          info.transform.matrix[row][3] -= origin[row];
      replaced = modInstance(resources, info, kept.replacement.meshHash, kept.hasKeys ? kept.keyValues.data() : nullptr,
                             kept.hasKeys ? kept.keys.count : 0, &offer);
    }
    if (replaced != kept.replaced) {
      kept.replaced = replaced;
      show(resources, handle, kept.visible && !replaced);
    }
    kept.held = offer.held;
    if (kept.held)
      resources.trackRetained(handle, true);
    // Hidden by the host, there is nothing to ask until it is shown.
    if (kept.held || !kept.visible)
      offered_.erase(handle);
  }

  void SceneReplacements::offer(NativeResources &resources, const float *origin) {
    // Another set of mods: which instances it names, and those a mod drew in
    // place of until now, which are shown again below if it no longer does.
    // (It holds none yet.)
    if (const uint64_t generation = modMeshGeneration(); generation != generation_) {
      generation_ = generation;
      offered_.clear();
      for (const auto &[handle, kept] : instances_) {
        kept->held = false;
        if (kept->replaced || (kept->visible && kept->named()))
          offered_.insert(handle);
      }
    }
    // A replacement that binds no material wears its host mesh's.
    resources.takeDisturbed(disturbed_);
    for (const uint64_t handle : disturbed_)
      if (const auto found = instances_.find(handle); found != instances_.end() && found->second->held) {
        found->second->held = false;
        releaseHeld(handle);
        offered_.insert(handle);
      }
    beginOffers(resources, origin && (origin[0] != 0 || origin[1] != 0 || origin[2] != 0));
    pass_.assign(offered_.begin(), offered_.end());
    // (An offer may wake others: again until none is left. A draw that takes
    // another's place each time is offered once a frame, as any.)
    for (int pass = 0; pass < 4; ++pass) {
      takeWoken(woken_);
      for (const uint64_t handle : woken_)
        if (const auto found = instances_.find(handle); found != instances_.end() && found->second->held) {
          found->second->held = false;
          offered_.insert(handle);
          pass_.push_back(handle);
        }
      if (pass_.empty())
        break;
      // As they were described: of several at one place the same one draws.
      std::sort(pass_.begin(), pass_.end());
      for (const uint64_t handle : pass_) {
        const auto found = instances_.find(handle);
        // (The runtime may have started anew since: no such instance.)
        if (found == instances_.end() || !resources.retained(handle)) {
          remove(handle);
          continue;
        }
        if (!found->second->held)
          offer(resources, origin, handle, *found->second);
      }
      pass_.clear();
    }
    endOffers();
  }
} // namespace remix::usd
