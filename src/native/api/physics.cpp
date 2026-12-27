// Physics effects (remix_physics_ext.h): the process's registry
// (scene/physics.h), which each Present publishes to the simulations.
#include "api/state.h"
#include "scene/physics.h"
#include <remix/remix_physics_ext.h>
#include <algorithm>
#include <cmath>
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
  void dropMaterials(const std::vector<uint64_t> &materials) {
    if (!materials.empty())
      resourceCall([&](auto &raster) {
        for (uint64_t material : materials)
          raster.destroyMaterial(reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(material)));
      });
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
  std::shared_ptr<remix::scene::BloodCanvas> canvas;
  const auto result = physicsCall([&](auto &physics) { return physics.splatter(*info, out, &canvas); });
  if (canvas)
    resourceCall([&](auto &raster) { raster.adoptMaterial(canvas->material->sourceHash, canvas->material); });
  return result;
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
  std::vector<uint64_t> gone;
  const auto result = physicsCall([&](auto &physics) {
    gone = physics.clearSplatters();
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
  dropMaterials(gone);
  return result;
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetSplatterMaterialEXT(remixapi_SplatterHandleEXT splatter,
                                                                          remixapi_MaterialHandle *out) {
  if (!out)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  *out = nullptr;
  return physicsCall([&](auto &physics) {
    const auto canvas = physics.canvas(splatter);
    if (!canvas)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    *out = reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(canvas->material->sourceHash));
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SplashSplatterEXT(remixapi_SplatterHandleEXT splatter, float u,
                                                                     float v, float radius, float amount, uint32_t seed,
                                                                     uint32_t flags) {
  return physicsCall([&](auto &physics) { return physics.splash(splatter, u, v, radius, amount, seed, flags); });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_TurnSplatterEXT(remixapi_SplatterHandleEXT splatter, float downU,
                                                                   float downV) {
  if (!std::isfinite(downU) || !std::isfinite(downV))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return physicsCall([&](auto &physics) {
    const auto canvas = physics.canvas(splatter);
    if (!canvas)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    canvas->down[0] = std::clamp(downU, -1.f, 1.f);
    canvas->down[1] = std::clamp(downV, -1.f, 1.f);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroySplatterEXT(remixapi_SplatterHandleEXT splatter) {
  std::vector<uint64_t> gone;
  const auto result = physicsCall([&](auto &physics) {
    if (const uint64_t material = physics.destroyCanvas(splatter))
      gone.push_back(material);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
  dropMaterials(gone);
  return result;
}
