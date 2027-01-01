// Scene instances (remix_native_ext.h): instances the runtime keeps and draws
// with one call a frame. Named exports only; the versioned interface table is
// unchanged. Validation, resolution and the per-frame draw live in
// scene/retained.cpp. Every call takes the API mutex like the other entry
// points.

#include "api/state.h"
#if REMIX_HAS_USD
#include "usd/capture.h"
#include "usd/replaceable.h"
#endif

using namespace remix::api;

#if REMIX_HAS_USD
// Mods replace scene instances too: usd/replaceable.h.
namespace {
  remix::usd::SceneReplacements g_replacements;
}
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
        g_replacements.describe(resources, outInstances[added], infos[added]);
#endif
      }
    } catch (...) {
#if REMIX_HAS_USD
      for (uint32_t i = 0; i < added; ++i)
        g_replacements.remove(outInstances[i]);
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
    g_replacements.describe(resources, instance, *info);
#endif
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL
remixapi_ChangeSceneInstancesEXT(const remixapi_SceneInstanceChangeEXT *changes, uint32_t count) {
  return resourceCall([&](auto &resources) {
#if REMIX_HAS_USD
    g_replacements.change(resources, changes, count);
#else
    resources.updateRetained(changes, count);
#endif
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_RemoveSceneInstancesEXT(const uint64_t *instances, uint32_t count) {
  return resourceCall([&](auto &resources) {
    resources.destroyRetained(instances, count);
#if REMIX_HAS_USD
    for (uint32_t i = 0; instances && i < count; ++i)
      g_replacements.remove(instances[i]);
#endif
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DrawSceneInstancesEXT(const float *origin) {
  return resourceCall([&](auto &resources) {
#if REMIX_HAS_USD
    const auto began = std::chrono::steady_clock::now();
    g_replacements.offer(resources, origin);
    const auto offered = std::chrono::steady_clock::now();
    g_sceneDrawNanoseconds[0] += uint64_t((offered - began).count());
#endif
    const auto replayBegan = std::chrono::steady_clock::now();
    resources.drawRetained(origin);
    g_sceneDrawNanoseconds[1] += uint64_t((std::chrono::steady_clock::now() - replayBegan).count());
#if REMIX_HAS_USD
    remix::usd::captureSceneInstances(resources, origin);
#endif
  });
}
}
