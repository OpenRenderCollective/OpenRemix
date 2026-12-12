// Scene instances (remix_native_ext.h): instances the runtime keeps and draws
// with one call a frame. Named exports only; the versioned interface table is
// unchanged. Validation, resolution and the per-frame draw live in
// scene/retained.cpp. Every call takes the API mutex like the other entry
// points.

#include "api/state.h"
#if REMIX_HAS_USD
#include "scene/validation.h"
#include "usd/capture.h"
#include "usd/mods.h"

#include <array>
#include <memory>
#include <unordered_map>
#include <vector>
#endif

using namespace remix::api;

#if REMIX_HAS_USD
// Mods replace scene instances too. One that names its replacement key
// (remixapi_InstanceInfoReplacementHashEXT: a host's static props) is kept
// here as well, as it was described; each DrawSceneInstancesEXT offers it to
// the mods as DrawInstance does, and hides the kept instance while a mod draws
// in its place. Mods load after the scene and change under it, so that is
// asked every frame. A description with a structure not copied below stays
// the runtime's alone, unreplaced.
namespace {
  struct Replaceable {
    remixapi_InstanceInfo info{};
    remixapi_InstanceIdentityEXT identity{};
    remixapi_InstanceInfoReplacementHashEXT replacement{};
    remixapi_InstanceReplacementKeysEXT keys{};
    remixapi_InstanceInfoBlendEXT blend{};
    remixapi_InstanceInfoCameraCullingEXT culling{};
    remixapi_InstanceInfoMaterialEXT material{};
    std::array<uint64_t, 8> keyValues{};
    bool hasIdentity = false, hasKeys = false, hasBlend = false, hasCulling = false, hasMaterial = false;
    bool visible = true;   // as the host has it
    bool replaced = false; // a mod drew in its place at the last draw: the kept instance is hidden
  };
  std::unordered_map<uint64_t, std::unique_ptr<Replaceable>> g_replaceable;

  struct Header {
    remixapi_StructType sType;
    const void *pNext;
  };

  std::unique_ptr<Replaceable> replaceable(const remixapi_InstanceInfo &info) {
    if (!remix::scene::extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_REPLACEMENT_HASH_EXT))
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
  remixapi_InstanceInfo described(Replaceable &r) {
    const void *next = nullptr;
    const auto chain = [&](auto &structure, bool present) {
      if (present) {
        std::memcpy(&structure.pNext, &next, sizeof(next));
        next = &structure;
      }
    };
    chain(r.material, r.hasMaterial);
    chain(r.blend, r.hasBlend);
    chain(r.culling, r.hasCulling);
    r.keys.keys = r.keyValues.data();
    chain(r.keys, r.hasKeys);
    chain(r.replacement, true);
    chain(r.identity, r.hasIdentity);
    auto info = r.info;
    std::memcpy(&info.pNext, &next, sizeof(next));
    return info;
  }

  template <typename Resources> void show(Resources &resources, uint64_t handle, bool visible) {
    remixapi_SceneInstanceChangeEXT change{};
    change.instance = handle;
    change.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
    change.visible = visible;
    resources.updateRetained(&change, 1);
  }
} // namespace
#endif

extern "C" {

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_AddSceneInstancesEXT(const remixapi_InstanceInfo *infos,
                                                                        uint32_t count, uint64_t *outInstances) {
  if (count && (!infos || !outInstances))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return resourceCall([&](auto &resources) {
    for (uint32_t i = 0; i < count; ++i)
      if (infos[i].sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO)
        throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    uint32_t added = 0;
    try {
      for (; added < count; ++added) {
        outInstances[added] = resources.createRetained(infos[added]);
#if REMIX_HAS_USD
        if (auto kept = replaceable(infos[added]))
          g_replaceable[outInstances[added]] = std::move(kept);
#endif
      }
    } catch (...) {
#if REMIX_HAS_USD
      for (uint32_t i = 0; i < added; ++i)
        g_replaceable.erase(outInstances[i]);
#endif
      // All or nothing: a refused description takes the ones before it along.
      resources.destroyRetained(outInstances, added);
      std::fill_n(outInstances, count, uint64_t(0));
      throw;
    }
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSceneInstanceEXT(uint64_t instance,
                                                                       const remixapi_InstanceInfo *info) {
  return resourceCall([&](auto &resources) {
    if (!info || info->sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO)
      throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    resources.updateRetained(instance, *info);
#if REMIX_HAS_USD
    // Its visibility stays: the host's, until the next draw asks the mods.
    bool visible = true;
    if (const auto found = g_replaceable.find(instance); found != g_replaceable.end()) {
      visible = found->second->visible;
      if (found->second->replaced)
        show(resources, instance, visible);
      g_replaceable.erase(found);
    }
    if (auto kept = replaceable(*info)) {
      kept->visible = visible;
      g_replaceable[instance] = std::move(kept);
    }
#endif
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL
remixapi_ChangeSceneInstancesEXT(const remixapi_SceneInstanceChangeEXT *changes, uint32_t count) {
  return resourceCall([&](auto &resources) {
#if REMIX_HAS_USD
    // A replaced instance takes the change and stays hidden.
    if (changes && !g_replaceable.empty()) {
      std::vector<remixapi_SceneInstanceChangeEXT> applied(changes, changes + count);
      for (auto &change : applied) {
        const auto found = g_replaceable.find(change.instance);
        if (found == g_replaceable.end())
          continue;
        auto &kept = *found->second;
        if (change.fields & REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT)
          kept.info.transform = change.transform;
        if (change.fields & REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT) {
          kept.visible = change.visible != 0;
          if (kept.replaced)
            change.visible = 0;
        }
      }
      resources.updateRetained(applied.data(), count);
      return;
    }
#endif
    resources.updateRetained(changes, count);
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_RemoveSceneInstancesEXT(const uint64_t *instances, uint32_t count) {
  return resourceCall([&](auto &resources) {
    resources.destroyRetained(instances, count);
#if REMIX_HAS_USD
    for (uint32_t i = 0; instances && i < count; ++i)
      g_replaceable.erase(instances[i]);
#endif
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DrawSceneInstancesEXT(const float *origin) {
  return resourceCall([&](auto &resources) {
#if REMIX_HAS_USD
    for (auto &[handle, kept] : g_replaceable) {
      bool replaced = false;
      if (kept->visible) {
        auto info = described(*kept);
        if (origin)
          for (int row = 0; row < 3; ++row)
            info.transform.matrix[row][3] -= origin[row];
        replaced = remix::usd::modInstance(resources, info, kept->replacement.meshHash,
                                           kept->hasKeys ? kept->keyValues.data() : nullptr,
                                           kept->hasKeys ? kept->keys.count : 0);
      }
      if (replaced != kept->replaced) {
        kept->replaced = replaced;
        show(resources, handle, kept->visible && !replaced);
      }
    }
#endif
    resources.drawRetained(origin);
#if REMIX_HAS_USD
    remix::usd::captureSceneInstances(resources, origin);
#endif
  });
}
}
