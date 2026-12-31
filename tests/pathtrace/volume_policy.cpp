#include "pathtrace/volume_policy.h"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approximately(float a, float b) { return std::abs(a - b) <= 1e-3f * std::max(std::abs(a), std::abs(b)); }
} // namespace

int main() {
  using namespace remix;
  using namespace remix::trace;
  TraceOptions options; // the game's fog: the defaults are volumetrics off, the override on
  options.volumetrics = true;
  options.volumetricOverride = false;
  GameFog fog;
  // No fog from the game and no override: no medium.
  require(!volumeMedium(options, fog).active, "No fog, no medium");
  // Exponential fog is the extinction itself.
  fog.mode = 1;
  fog.density = .002f;
  auto medium = volumeMedium(options, fog);
  require(medium.active && approximately(medium.extinction, .002f), "Exponential fog density is the extinction");
  // Linear fog and squared-exponential fog leave 5% where their curve does.
  fog.mode = 3;
  fog.end = 6000;
  medium = volumeMedium(options, fog);
  require(medium.active && approximately(std::exp(-medium.extinction * 6000), volumeVisibility), "Linear fog ends at 5%");
  fog.mode = 2;
  fog.density = .001f;
  medium = volumeMedium(options, fog);
  const float distance = std::sqrt(-std::log(volumeVisibility)) / .001f;
  require(approximately(std::exp(-medium.extinction * distance), volumeVisibility), "exp2 fog matches at its 5% distance");
  // The fog colour tints the scattering; its level is left to the lights.
  fog.color[0] = .5f;
  fog.color[1] = .25f;
  fog.color[2] = 0;
  medium = volumeMedium(options, fog);
  require(medium.albedo[0] == 1 && medium.albedo[1] > 0 && medium.albedo[1] < .5f && medium.albedo[2] == 0,
          "Fog colour is normalized to its brightest channel, in linear light");
  fog.color[0] = fog.color[1] = 0;
  require(volumeMedium(options, fog).albedo[1] == 1, "Black fog scatters white");
  // A fog mode without its parameter is no fog.
  fog.mode = 3;
  fog.end = 0;
  require(!volumeMedium(options, fog).active, "Linear fog without an end is no fog");
  // The override replaces the game's fog: meters, through the scene scale.
  options.volumetricOverride = true;
  options.volumetricDistance = 100;
  options.sceneScale = .0254f; // inches
  options.volumetricColor[2] = .5f;
  medium = volumeMedium(options, fog);
  require(medium.active && approximately(std::exp(-medium.extinction * 100 / .0254f), volumeVisibility),
          "Override distance is in meters");
  require(medium.albedo[2] == .5f, "Override colour");
  options.volumetrics = false;
  require(!volumeMedium(options, fog).active, "Volumetrics off");
  // Grid sizes stay within what the buffers are sized for.
  options.volumetricCells = 47;
  require(volumeCells(options) == 46, "Cells per side are even");
  options.volumetricCells = 1000;
  options.volumetricLevels = 0;
  require(volumeCells(options) == 96 && volumeLevels(options) == 1, "Grid size limits");
  // The defaults are the Ultra quality and Immediate response presets.
  const TraceOptions defaults;
  require(defaults.volumetricCellSize == volumeQualities[3].cellSize &&
              defaults.volumetricCells == volumeQualities[3].cells &&
              defaults.volumetricLevels == volumeQualities[3].levels &&
              defaults.volumetricSteps == volumeQualities[3].steps,
          "Default quality is the Ultra preset");
  require(defaults.volumetricUpdateInterval == volumeResponses[3].interval &&
              defaults.volumetricHistory == volumeResponses[3].history,
          "Default response is the Immediate preset");
  // Raster fog's glow: a sphere light's slot carries its power for the
  // sample budget's shares, and the header the budget and the moving jitter.
  {
    TraceOptions glowOptions;
    glowOptions.volumetrics = glowOptions.volumetricRaster = true;
    glowOptions.volumetricRasterGlowSun = glowOptions.volumetricRasterGlowSky = false;
    glowOptions.volumetricLightScale = 2;
    glowOptions.volumetricRasterBudget = 24;
    std::vector<scene::LightEmitter> emitters(1);
    auto &e = emitters[0];
    e.positionRadius[0] = 3;
    e.positionRadius[3] = .5f;
    e.radiance[0] = e.radiance[1] = e.radiance[2] = 4;
    e.corners[1][3] = 1;
    const float eye[3] = {}, forward[3] = {1, 0, 0}, sun[3] = {0, 0, -1}, sunRadiance[4] = {};
    std::vector<std::pair<float, uint32_t>> scored;
    auto header = std::make_unique<RasterGlowHeader>();
    RasterGlowFrame glow;
    require(
        rasterGlowFrame(glowOptions, emitters, {}, true, eye, forward, sun, sunRadiance, 10, scored, *header, glow) &&
            glow.lights == 1,
        "One sphere light glows");
    require(approximately(header->lights[0].power, 4 * .25f * 3.14159265f * 2), "A glow slot carries its power");
    require(header->budget == 24 && header->temporal == 1, "The header carries the budget and the moving jitter");
    glowOptions.volumetricRasterBudget = 5000;
    glowOptions.volumetricRasterTemporal = false;
    rasterGlowFrame(glowOptions, emitters, {}, true, eye, forward, sun, sunRadiance, 10, scored, *header, glow);
    require(header->budget == 1024 && header->temporal == 0, "The budget is capped; the jitter can hold still");
  }
  {
    // Raster fog's density noise: on by default, of its tuned size and wind.
    TraceOptions noiseOptions;
    require(noiseOptions.volumetricRasterNoise == 1 && noiseOptions.volumetricRasterNoiseScale == .8f &&
                noiseOptions.volumetricRasterNoiseSunScale == 2 && noiseOptions.volumetricRasterNoiseSpeed == .27f &&
                noiseOptions.volumetricRasterNoiseDirection == 139 && noiseOptions.volumetricRasterNoiseDistance == 7 &&
                noiseOptions.volumetricRasterNoiseSteps == 8,
            "Noise defaults");
    // Off: its fields zero.
    noiseOptions.volumetricRasterNoise = 0;
    noiseOptions.volumetricRasterNoiseSunScale = 0;
    noiseOptions.sceneScale = .5f;
    float noise[4] = {1, 1, 1, 1}, windCells[4] = {1, 1, 1, 1}, sun[4] = {1, 1, 1, 1}, detail[4] = {1, 1, 1, 1};
    double wind[3] = {}, phase = 0;
    require(!rasterFogNoise(noiseOptions, 2, .05f, .001f, wind, phase, noise, windCells, sun, detail) && noise[0] == 0 && noise[3] == 0 &&
                windCells[0] == 0 && sun[3] == 0 && detail[0] == 0,
            "No noise with no strength");
    noiseOptions.volumetricRasterNoise = .5f;
    noiseOptions.volumetricRasterNoiseScale = 8;
    noiseOptions.volumetricRasterNoiseSpeed = 2;
    noiseOptions.volumetricRasterNoiseDirection = 90;
    noiseOptions.volumetricRasterNoiseDistance = 100;
    noiseOptions.volumetricRasterNoiseSteps = 40;
    require(rasterFogNoise(noiseOptions, 2, .05f, .001f, wind, phase, noise, windCells, sun, detail), "Noise with a strength");
    require(noise[0] == .5f && approximately(noise[1], 1 / 16.f) && approximately(noise[2], 200) && noise[3] == 16,
            "Noise fields: strength, cells per unit, reach in units, capped samples");
    require(sun[3] == 0, "The sun's glow takes the fog's noise by default");
    require(detail[0] == 5 && approximately(detail[1], 2) && approximately(detail[2], .001f),
            "Detail fields: octaves, warp, the pixel's angle");
    // The warp's field (cells twice the noise's, 32 units) drifts 0.34 m/s:
    // 0.034 units in 0.05 s, 0.034 / 32 of its cells.
    require(approximately(float(phase), .034f / 32) && approximately(windCells[3], .034f / 32),
            "The warp drifts in its own cells");
    // 2 m/s for 0.05 s at 0.5 m a unit: 0.2 units, at 90 degrees across z up
    // (from x towards y): 0.2 / 16 cells.
    require(std::abs(wind[0]) < 1e-9 && approximately(float(wind[1]), .2f) && wind[2] == 0,
            "The wind blows across the up axis");
    require(approximately(windCells[1], .2f / 16), "The wind in the noise's cells");
    rasterFogNoise(noiseOptions, 2, 10, .001f, wind, phase, noise, windCells, sun, detail);
    require(approximately(float(wind[1]), .6f), "A long frame moves the wind at most 0.1 s");
    // The sun's own size: its cells per unit and the wind in them.
    noiseOptions.volumetricRasterNoiseSunScale = 2;
    rasterFogNoise(noiseOptions, 2, 0, .001f, wind, phase, noise, windCells, sun, detail);
    require(approximately(sun[3], .25f) && approximately(sun[1], .6f * .25f), "The sun's noise has its own size");
    // Far along, each noise's wind stays within twice the 256 cells it
    // repeats over (the warp's field is at half its frequency), the warp's
    // phase within 256.
    wind[1] = 1e6;
    phase = 256. * 4000 + .25;
    rasterFogNoise(noiseOptions, 2, 0, .001f, wind, phase, noise, windCells, sun, detail);
    require(windCells[1] >= 0 && windCells[1] < 512 && sun[1] >= 0 && sun[1] < 512 && windCells[3] >= 0 &&
                windCells[3] < 256,
            "The wind wraps in each noise's cells");
    require(approximately(sun[1], float(std::fmod(1e6 * .25, 512.))) &&
                approximately(windCells[1], float(std::fmod(1e6 / 16, 512.))) && approximately(windCells[3], .25f),
            "Wrapping changes nothing within a noise");
  }
  {
    // The light that cells were lit by, and another.
    const float down[4] = {0, 0, -1, 0}, aside[4] = {.5f, 0, -.866f, 0}, near_[4] = {.05f, 0, -.9987f, 0};
    const float day[4] = {3, 3, 3, 1}, later[4] = {2.6f, 2.5f, 2.3f, 1}, night[4] = {}, game[4] = {1, 1, 1, 1};
    const float map[4] = {1, 1, 1, 7}, other[4] = {1, 1, 1, 9}, flat[4] = {1, 1, 1, 0};
    const VolumeLight lit(down, day, map);
    require(!lit.differs(lit) && !lit.differs(VolumeLight(near_, later, other)), "A day going by relit the cells");
    require(lit.differs(VolumeLight(aside, day, map)), "A sun elsewhere left the cells as they were");
    require(lit.differs(VolumeLight(down, game, map)) && lit.differs(VolumeLight(down, night, map)),
            "Another sun left the cells as they were");
    require(lit.differs(VolumeLight(down, day, flat)), "Another sky left the cells as they were");
    require(VolumeLight().differs(lit) && !VolumeLight(down, night, night).differs(VolumeLight(aside, night, night)),
            "The dark's direction is none");
  }
  return 0;
}
