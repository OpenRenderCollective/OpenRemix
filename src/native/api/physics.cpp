// Physics effects (remix_physics_ext.h): the process's registry
// (scene/physics.h), which each Present publishes to the simulations.
#include "api/state.h"
#include "scene/physics.h"
#include <remix/remix_physics_ext.h>
#include <cstring>

using namespace remix::api;

namespace {
  template <typename F> remixapi_ErrorCode physicsCall(F &&call) {
    std::lock_guard lock(g_apiMutex);
    if (!g_runtime.isInitialized())
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    if (g_runtime.hasFailed())
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    return call(remix::scene::physics());
  }
} // namespace

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetPhysicsCapabilitiesEXT(remixapi_PhysicsCapabilitiesEXT *out) {
  if (!out || out->sType != REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) {
    const auto capabilities = physics.capabilities();
    out->flags = capabilities.flags;
    out->maxExplosions = capabilities.maxExplosions;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateExplosionEXT(const remixapi_ExplosionInfoEXT *info,
                                                                     remixapi_ExplosionHandleEXT *out) {
  if (!info)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) { return physics.create(*info, out); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyExplosionEXT(remixapi_ExplosionHandleEXT explosion) {
  return physicsCall([&](auto &physics) { return physics.destroy(explosion); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetPhysicsStatisticsEXT(remixapi_PhysicsStatisticsEXT *out) {
  if (!out || out->structSize < sizeof(remixapi_PhysicsStatisticsEXT))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) {
    const auto statistics = physics.statistics();
    std::memcpy(out, &statistics, sizeof(statistics));
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_EmitVolumeSourcesEXT(const remixapi_VolumeSourceEXT *sources,
                                                                       uint32_t count) {
  if (count && !sources)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) { return physics.emit(sources, count); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateSplatterEXT(const remixapi_SplatterInfoEXT *info,
                                                                    remixapi_SplatterHandleEXT *out) {
  if (!info)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) { return physics.splatter(*info, out); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetSplatterStateEXT(remixapi_SplatterHandleEXT splatter,
                                                                      uint32_t *out) {
  if (!out)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) {
    *out = physics.splatterState(splatter);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ClearSplattersEXT(void) {
  return physicsCall([&](auto &physics) {
    physics.clearSplatters();
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}
