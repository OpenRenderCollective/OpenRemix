#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace remix::config {
  // A magnifier lens in front of the camera (remixapi_SkyLensEXT), in render
  // space: axis, right and up are orthonormal.
  struct SkyLens {
    bool active = false;
    // Counts the times the slot's image lost its history (a new lens, a zoom step).
    uint64_t cutGeneration = 0;
    float eyepieceCenter[3] = {}, objectiveCenter[3] = {};
    float axis[3] = {0, 0, 1}, right[3] = {1, 0, 0}, up[3] = {0, 1, 0};
    float eyepieceRadius = 0, apertureAspect = 0, magnification = 1;
  };
  inline constexpr uint32_t skyLensCount = 4;

  // A local fog volume (remixapi_SkyFogVolumeEXT), in render space.
  struct SkyFogVolume {
    bool ellipsoid = false;
    uint32_t blend = 0; // 0 add, 1 subtract, 2 replace
    float center[3] = {}, halfAxes[3][3] = {};
    float softness = 0, visibilityMeters = 0, subtractShare = 0, anisotropy = 0;
    float albedo[3] = {}, emission[3] = {}, ambient[3] = {};
  };

  // What the game sets on the sky through remix_sky_ext.h: runtime state,
  // never saved, applied over the profile's sky settings unless the profile
  // ignores game control (SkySettings::ignoreGameControl). Each part counts
  // its changes, so the renderer acts on a change once.
  struct SkyControl {
    // Weather: a NUMOS preset (empty: the profile's own weather) with
    // weather fields over it, eased in over transitionSeconds. Cleared, the
    // weather eases back to the profile's.
    uint64_t weatherGeneration = 0;
    bool weather = false;
    std::string preset;
    std::map<std::string, float> fields;
    float transitionSeconds = 0;
    // The game's precipitation intensity, 0 to 1 (rain and snow particles
    // follow it); negative: the preset's own.
    float precipitation = -1;

    // Time of day: hours 0 to 24, day of the year (0: the profile's), and
    // the day's length in real minutes while the clock runs (0: stopped).
    uint64_t timeGeneration = 0;
    bool time = false;
    float timeOfDayHours = 12;
    int32_t dayOfYear = 0;
    float dayLengthMinutes = 0;

    // The game's sun and moon (world space, toward them), each in place of
    // the time of day's when set; the moon's phase 0 to 1, or negative: from
    // the sun.
    uint64_t lightsGeneration = 0;
    bool sun = false, moon = false;
    float sunDirection[3] = {0, 0, 1};
    float moonDirection[3] = {0, 0, 1};
    float moonPhase = -1;

    // A lightning strike, at a position (render space) or placed as an
    // automatic one.
    uint64_t lightningGeneration = 0;
    bool lightningAtPosition = false;
    float lightningPosition[3] = {};

    // The magnifier lenses, by slot. They are the game's geometry rather than
    // the sky's look, so they apply even while the profile ignores game control.
    SkyLens lenses[skyLensCount];

    // Where the camera is (remixapi_SkyPlaceEXT) and the scene's fog volumes,
    // lowest priority first; as the lenses, whatever the profile ignores.
    bool interior = false, sealed = false;
    uint64_t worldGeneration = 0; // counts the changes of the world
    std::vector<SkyFogVolume> fogVolumes;
  };

  // What the sky did last frame, for remix_sky_ext.h and the Sky tab.
  struct SkyState {
    bool active = false;
    // The scene's distant light: 0 none, 1 sun, 2 moon, 3 lightning.
    uint32_t light = 0;
    float lightDirection[3] = {0, 0, -1};
    float timeOfDayHours = 0;
    // The weather's transition, 0 to 1 (1: settled), and its cloud coverage.
    float weatherTransition = 1;
    float cloudCoverage = 0;
    // The precipitation intensity in force (SkyControl::precipitation, or
    // the weather preset's).
    float precipitation = 0;
    std::string preset;
  };
} // namespace remix::config
