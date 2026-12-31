#include "api/state.h"
#include <remix/remix_sky_ext.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>
#if REMIX_HAS_NUMOS
#include <numos/weather.h>
#endif

using namespace remix::api;

namespace {
  // Runs `work` on the game's sky control under the API lock.
  template <class Work> remixapi_ErrorCode withControl(Work &&work) {
    try {
      std::lock_guard lock(g_apiMutex);
      if (!g_runtime.isInitialized())
        return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
      return work(g_runtime.skyControl());
    } catch (...) {
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }
  }

  bool finite(float value) { return std::isfinite(value); }
  bool finite(const float *v) { return finite(v[0]) && finite(v[1]) && finite(v[2]); }

  static_assert(REMIXAPI_SKY_LENS_COUNT_EXT == remix::config::skyLensCount);

  // v scaled to unit length; false for a vector too short to have a direction.
  bool normalize(float *v) {
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(length > 1e-12f))
      return false;
    for (int i = 0; i < 3; ++i)
      v[i] /= length;
    return true;
  }

  void cross(const float *a, const float *b, float *out) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
  }
} // namespace

extern "C" {
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyTimeEXT(const remixapi_SkyTimeEXT *time) {
  if (time && (time->structSize != sizeof(*time) || !finite(time->timeOfDayHours) || !finite(time->dayLengthMinutes) ||
               time->dayOfYear < 0 || time->dayOfYear > 365))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return withControl([&](remix::config::SkyControl &control) {
    ++control.timeGeneration;
    control.time = time != nullptr;
    if (time) {
      control.timeOfDayHours = std::clamp(time->timeOfDayHours, 0.f, 24.f);
      control.dayOfYear = time->dayOfYear;
      control.dayLengthMinutes = std::max(time->dayLengthMinutes, 0.f);
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyLightsEXT(const remixapi_SkyLightsEXT *lights) {
  const auto direction = [](const float *v) {
    return finite(v[0]) && finite(v[1]) && finite(v[2]) && v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > 1e-12f;
  };
  if (lights && (lights->structSize != sizeof(*lights) || !finite(lights->moonPhase) ||
                 ((lights->flags & REMIXAPI_SKY_LIGHTS_SUN_EXT) && !direction(lights->sunDirection)) ||
                 ((lights->flags & REMIXAPI_SKY_LIGHTS_MOON_EXT) && !direction(lights->moonDirection))))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return withControl([&](remix::config::SkyControl &control) {
    ++control.lightsGeneration;
    control.sun = lights && (lights->flags & REMIXAPI_SKY_LIGHTS_SUN_EXT);
    control.moon = lights && (lights->flags & REMIXAPI_SKY_LIGHTS_MOON_EXT);
    if (control.sun)
      std::copy_n(lights->sunDirection, 3, control.sunDirection);
    if (control.moon) {
      std::copy_n(lights->moonDirection, 3, control.moonDirection);
      control.moonPhase = lights->moonPhase < 0 ? -1.f : lights->moonPhase - std::floor(lights->moonPhase);
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyWeatherPresetEXT(const char *preset, float transitionSeconds,
                                                                          float precipitation) {
  if (!finite(transitionSeconds) || !finite(precipitation))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  const std::string name = preset ? preset : "";
#if REMIX_HAS_NUMOS
  numos::WeatherPreset known;
  if (!name.empty() && !numos::weatherPresetFromName(name.c_str(), known))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
#endif
  return withControl([&](remix::config::SkyControl &control) {
    ++control.weatherGeneration;
    control.weather = true;
    control.preset = name;
    control.fields.clear();
    control.transitionSeconds = std::max(transitionSeconds, 0.f);
    control.precipitation = precipitation < 0 ? -1.f : std::min(precipitation, 1.f);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyWeatherFieldEXT(const char *field, float value,
                                                                         float transitionSeconds) {
  if (!field || !finite(value) || !finite(transitionSeconds))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
#if REMIX_HAS_NUMOS
  size_t count = 0;
  const auto *fields = numos::weatherFields(count);
  if (std::none_of(fields, fields + count, [&](const auto &info) { return std::strcmp(info.name, field) == 0; }))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
#endif
  return withControl([&](remix::config::SkyControl &control) {
    ++control.weatherGeneration;
    control.weather = true;
    control.fields[field] = value;
    control.transitionSeconds = std::max(transitionSeconds, 0.f);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ClearSkyWeatherEXT(float transitionSeconds) {
  if (!finite(transitionSeconds))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return withControl([&](remix::config::SkyControl &control) {
    ++control.weatherGeneration;
    control.weather = false;
    control.preset.clear();
    control.fields.clear();
    control.transitionSeconds = std::max(transitionSeconds, 0.f);
    control.precipitation = -1;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_TriggerSkyLightningEXT(const float *position) {
  if (position && !(finite(position[0]) && finite(position[1]) && finite(position[2])))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return withControl([&](remix::config::SkyControl &control) {
    ++control.lightningGeneration;
    control.lightningAtPosition = position != nullptr;
    if (position)
      std::copy_n(position, 3, control.lightningPosition);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyLensEXT(uint32_t slot, const remixapi_SkyLensEXT *lens) {
  if (slot >= remix::config::skyLensCount)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  remix::config::SkyLens next;
  bool cut = false;
  if (lens) {
    if (lens->structSize != sizeof(*lens) || (lens->flags & ~REMIXAPI_SKY_LENS_FLAG_CUT_EXT) ||
        !finite(lens->eyepieceCenter) || !finite(lens->objectiveCenter) || !finite(lens->axis) || !finite(lens->up) ||
        !finite(lens->magnification) || !finite(lens->eyepieceRadius) || !finite(lens->apertureAspect) ||
        !(lens->magnification > 0) || !(lens->eyepieceRadius > 0) || lens->apertureAspect < 0)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    next.active = true;
    cut = (lens->flags & REMIXAPI_SKY_LENS_FLAG_CUT_EXT) != 0;
    std::copy_n(lens->eyepieceCenter, 3, next.eyepieceCenter);
    std::copy_n(lens->objectiveCenter, 3, next.objectiveCenter);
    std::copy_n(lens->axis, 3, next.axis);
    next.eyepieceRadius = lens->eyepieceRadius;
    next.apertureAspect = lens->apertureAspect;
    next.magnification = lens->magnification;
    if (!normalize(next.axis))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    if (next.apertureAspect > 0) {
      // The rectangle's frame: its height direction made perpendicular to the axis.
      cross(lens->up, next.axis, next.right);
      if (!normalize(next.right))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      cross(next.axis, next.right, next.up);
    }
  }
  return withControl([&](remix::config::SkyControl &control) {
    auto &stored = control.lenses[slot];
    next.cutGeneration = stored.cutGeneration + (cut || next.active != stored.active);
    stored = next;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyPlaceEXT(const remixapi_SkyPlaceEXT *place) {
  constexpr uint32_t known = REMIXAPI_SKY_PLACE_INTERIOR_EXT | REMIXAPI_SKY_PLACE_SEALED_EXT |
                             REMIXAPI_SKY_PLACE_WORLD_CHANGED_EXT;
  if (place && (place->structSize != sizeof(*place) || (place->flags & ~known) ||
                ((place->flags & REMIXAPI_SKY_PLACE_SEALED_EXT) && !(place->flags & REMIXAPI_SKY_PLACE_INTERIOR_EXT))))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  return withControl([&](remix::config::SkyControl &control) {
    const uint32_t flags = place ? place->flags : 0;
    control.interior = (flags & REMIXAPI_SKY_PLACE_INTERIOR_EXT) != 0;
    control.sealed = (flags & REMIXAPI_SKY_PLACE_SEALED_EXT) != 0;
    control.worldGeneration += (flags & REMIXAPI_SKY_PLACE_WORLD_CHANGED_EXT) != 0;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  });
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SetSkyFogVolumesEXT(const remixapi_SkyFogVolumeEXT *volumes,
                                                                       uint32_t count) {
  if (count > REMIXAPI_SKY_FOG_VOLUME_COUNT_EXT || (count && !volumes))
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  const auto share = [](float value) { return value >= 0 && value <= 1; };
  const auto light = [](const float *v) { return finite(v) && v[0] >= 0 && v[1] >= 0 && v[2] >= 0; };
  try {
    std::vector<remix::config::SkyFogVolume> next;
    next.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      const auto &volume = volumes[i];
      if (volume.structSize != sizeof(volume) || volume.shape > REMIXAPI_SKY_FOG_VOLUME_ELLIPSOID_EXT ||
          volume.blend > REMIXAPI_SKY_FOG_VOLUME_REPLACE_EXT || !finite(volume.center) ||
          !finite(volume.halfAxes[0]) || !finite(volume.halfAxes[1]) || !finite(volume.halfAxes[2]) ||
          !share(volume.softness) || !finite(volume.visibilityMeters) || !share(volume.subtractShare) ||
          !share(volume.albedo[0]) || !share(volume.albedo[1]) || !share(volume.albedo[2]) ||
          !(std::abs(volume.anisotropy) <= .95f) || !light(volume.emission) || !light(volume.ambient) ||
          (volume.blend != REMIXAPI_SKY_FOG_VOLUME_SUBTRACT_EXT && !(volume.visibilityMeters > 0)))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      // The axes span a volume, whatever their lengths.
      float axes[3][3], side[3];
      std::memcpy(axes, volume.halfAxes, sizeof(axes));
      if (!normalize(axes[0]) || !normalize(axes[1]) || !normalize(axes[2]))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      cross(axes[0], axes[1], side);
      if (!(std::abs(side[0] * axes[2][0] + side[1] * axes[2][1] + side[2] * axes[2][2]) > 1e-4f))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      auto &stored = next.emplace_back();
      stored.ellipsoid = volume.shape == REMIXAPI_SKY_FOG_VOLUME_ELLIPSOID_EXT;
      stored.blend = volume.blend;
      std::copy_n(volume.center, 3, stored.center);
      std::memcpy(stored.halfAxes, volume.halfAxes, sizeof(stored.halfAxes));
      stored.softness = volume.softness;
      stored.visibilityMeters = volume.visibilityMeters;
      stored.subtractShare = volume.subtractShare;
      stored.anisotropy = volume.anisotropy;
      std::copy_n(volume.albedo, 3, stored.albedo);
      std::copy_n(volume.emission, 3, stored.emission);
      std::copy_n(volume.ambient, 3, stored.ambient);
    }
    return withControl([&](remix::config::SkyControl &control) {
      control.fogVolumes = std::move(next);
      return REMIXAPI_ERROR_CODE_SUCCESS;
    });
  } catch (...) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
}

REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetSkyStateEXT(remixapi_SkyStateEXT *out) {
  if (!out || out->structSize < 8)
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  try {
    std::lock_guard lock(g_apiMutex);
    if (!g_runtime.isInitialized())
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    const auto state = g_runtime.skyState();
    remixapi_SkyStateEXT result{};
    result.structSize = sizeof(result);
    result.version = 1;
#if REMIX_HAS_NUMOS
    result.flags = 1u;
#endif
    result.flags |= uint32_t(state.active) << 1;
    result.light = state.light;
    std::copy_n(state.lightDirection, 3, result.lightDirection);
    result.timeOfDayHours = state.timeOfDayHours;
    result.weatherTransition = state.weatherTransition;
    result.cloudCoverage = state.cloudCoverage;
    result.precipitation = state.precipitation;
    std::strncpy(result.weatherPreset, state.preset.c_str(), std::size(result.weatherPreset) - 1);
    std::memcpy(out, &result, std::min(size_t(out->structSize), sizeof(result)));
    return REMIXAPI_ERROR_CODE_SUCCESS;
  } catch (...) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
}
}
