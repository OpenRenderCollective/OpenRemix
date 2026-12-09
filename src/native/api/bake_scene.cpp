#include "api/state.h"
#include <SDL3/SDL.h>
#include <remix/remix_bake_ext.h>
#include <remix/remix_reflection_ext.h>

extern "C" REMIXAPI uint32_t REMIXAPI_CALL remixapi_GetReflectionBindingVersionEXT(void) {
#if REMIX_METAL
  return 0;
#else
  return REMIXAPI_REFLECTION_BINDING_VERSION_EXT;
#endif
}

extern "C" REMIXAPI remixapi_ErrorCode REMIXAPI_CALL
remixapi_SetBakeSceneEXT(const remixapi_BakeSceneInfoEXT *info) {
#if REMIX_METAL
  (void)info;
  return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
  return remix::api::resourceCall([&](auto &resources) {
    const auto before = resources.bakeScene();
    const auto started = SDL_GetTicksNS();
    resources.setBakeScene(info);
    const double ms = double(SDL_GetTicksNS() - started) / 1e6;
    // Each new scene is a capture (and a bake restarted): a host re-capturing
    // every frame stalls everything behind the API lock. Logged sparsely.
    static uint64_t captures = 0;
    if (const auto &after = resources.bakeScene(); after && after != before &&
        (++captures <= 16 || (captures & (captures - 1)) == 0))
      SDL_Log("OpenRemix bake scene capture #%llu: %zu lights, %zu draws, ready %d, %.1f ms, because: %s",
              (unsigned long long)captures, after->lights.size(), after->draws.size(), int(after->ready), ms,
              before ? resources.bakeStale() : "first");
  });
#endif
}

extern "C" REMIXAPI remixapi_ErrorCode REMIXAPI_CALL
remixapi_GetBakeStatisticsEXT(remixapi_BakeStatisticsEXT *out) {
  if (!out || out->structSize < sizeof(*out))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
#if REMIX_METAL
  return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
  try {
    std::lock_guard lock(remix::api::g_apiMutex);
    if (!remix::api::g_runtime.isInitialized())
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    *out = remix::api::g_runtime.bakingStatistics();
    return REMIXAPI_ERROR_CODE_SUCCESS;
  } catch (...) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
#endif
}

extern "C" REMIXAPI remixapi_ErrorCode REMIXAPI_CALL
remixapi_SetReflectionVolumesEXT(const remixapi_ReflectionVolumesInfoEXT *info) {
#if REMIX_METAL
  (void)info;
  return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
#else
  return remix::api::resourceCall([&](auto &resources) { resources.setReflectionVolumes(info); });
#endif
}
