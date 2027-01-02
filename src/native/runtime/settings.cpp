#include "runtime/settings.h"
#include "runtime/float_chars.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <set>
#include <type_traits>
#if REMIX_HAS_NUMOS
#include <numos/settings.h>
#endif

namespace remix::config {
  PhysicsSettings withQuality(PhysicsSettings settings) {
    struct Level {
      float cells[3]; // explosions, fires, steam: metres
      uint32_t blocks[3];
      float steps;
      uint32_t marchSteps;
    };
    // (A blast in finer cells crosses several in a step, and its smoke is striped.)
    // (A tall plume's steam has to fit well within its blocks: past three
    // quarters of them Flow refuses what is new, and smoke that was thrown aside
    // ended in flat faces.)
    static constexpr Level levels[] = {{{.06f, .03f, .08f}, {768, 512, 512}, 30, 64},
                                       {{.04f, .02f, .0625f}, {1536, 1024, 1024}, 60, 128},
                                       {{.04f, .016f, .05f}, {2560, 1536, 1536}, 60, 192}};
    if (settings.quality < std::size(levels)) {
      const auto &level = levels[settings.quality];
      settings.cellSize = level.cells[0], settings.maxBlocks = level.blocks[0];
      settings.fire.cellSize = level.cells[1], settings.fire.maxBlocks = level.blocks[1];
      settings.vapour.cellSize = level.cells[2], settings.vapour.maxBlocks = level.blocks[2];
      settings.stepsPerSecond = level.steps, settings.marchSteps = level.marchSteps;
    }
    return settings;
  }
  TraceOptions appliedTrace(const Settings &settings) {
    auto options = normalized(settings.trace);
    options.waterWaves &= settings.physics.flowEnabled;
    options.blood &= settings.physics.flowEnabled;
    return options;
  }

  namespace {
    struct Entry {
      std::string key;
      std::function<std::string(const Settings &)> read;
      std::function<bool(Settings &, std::string_view)> write;
    };
    template <typename T> std::string number(T value) {
      if constexpr (std::is_floating_point_v<T>)
        return formatFloat(value);
      else {
        char buffer[64];
        auto result = std::to_chars(buffer, buffer + sizeof(buffer), unsigned(value));
        return {buffer, result.ptr};
      }
    }
    template <typename T> bool readNumber(std::string_view text, T &value) {
      if constexpr (std::is_unsigned_v<T>) {
        // Retain the configuration API's historical integer/boolean aliases.
        // (True and False: as rtx.conf files and Remix hosts write them.)
        if (text == "true" || text == "True") {
          value = 1;
          return true;
        }
        if (text == "false" || text == "False") {
          value = 0;
          return true;
        }
      }
      if constexpr (std::is_floating_point_v<T>)
        return parseFloat(text, value);
      else {
        auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        return result.ec == std::errc{} && result.ptr == text.data() + text.size();
      }
    }
    template <typename Access>
    Entry scalar(std::string key, Access access, double low, double high, double gap = 0, bool sentinel = false) {
      return {std::move(key), [=](const Settings &s) { return number(access(s)); },
              [=](Settings &s, std::string_view text) {
                using T = std::remove_cvref_t<decltype(access(s))>;
                using Parsed = std::conditional_t<std::is_same_v<T, bool>, unsigned, T>;
                Parsed value{};
                if (!readNumber(text, value) || !std::isfinite(double(value)) ||
                    (sentinel && double(value) == -1
                         ? false
                         : value < Parsed(low) || value > Parsed(high) || (value > 0 && value < Parsed(gap))))
                  return false;
                access(s) = T(value);
                return true;
              }};
    }
    template <typename Access> Entry choices(std::string key, Access access, std::vector<std::string> values) {
      return {std::move(key),
              [=](const Settings &s) {
                size_t index = size_t(access(s));
                return index < values.size() ? values[index] : "invalid";
              },
              [=](Settings &s, std::string_view text) {
                auto found = std::find(values.begin(), values.end(), text);
                if (found == values.end())
                  return false;
                access(s) = std::remove_cvref_t<decltype(access(s))>(found - values.begin());
                return true;
              }};
    }
    // Stores one NUMOS setting in its normalised form; without NUMOS, as given.
    // An empty value takes the setting back: NUMOS's default holds again.
    SetResult setAtmosphere(std::map<std::string, std::string> &atmosphere, std::string_view key,
                            std::string_view value) {
#if REMIX_HAS_NUMOS
      const auto *info = numos::findSetting(key);
      if (!info)
        return SetResult::Unknown;
      if (value.empty()) {
        atmosphere.erase(std::string(key));
        return SetResult::Success;
      }
      numos::Settings scratch;
      if (!numos::setSetting(scratch, key, value))
        return SetResult::Invalid;
      atmosphere[std::string(key)] = numos::formatSetting(scratch, *info);
#else
      if (value.empty())
        atmosphere.erase(std::string(key));
      else
        atmosphere[std::string(key)] = std::string(value);
#endif
      return SetResult::Success;
    }
    // Moves deprecated NUMOS settings into their replacements, once per load.
    void migrateAtmosphere(Settings &settings, std::vector<std::string> &notices) {
#if REMIX_HAS_NUMOS
      auto &atmosphere = settings.sky.atmosphere;
      bool deprecated = false;
      for (const auto &[key, value] : atmosphere)
        deprecated |= numos::isDeprecated(*numos::findSetting(key));
      if (!deprecated)
        return;
      std::string text;
      for (const auto &[key, value] : atmosphere)
        text += key + " = " + value + "\n";
      numos::Settings before, after;
      numos::ExplicitSettings explicitlySet;
      numos::applyConfig(before, text);
      numos::applyConfig(after, text, &explicitlySet);
      // NUMOS's legacy scale is Remix's rtx.sceneScale: 100 x it is game units per metre.
      numos::migrateDeprecated(after, explicitlySet, .01f / settings.trace.sceneScale);
      for (const auto &info : numos::settingInfos()) {
        if (numos::isDeprecated(info)) {
          if (atmosphere.erase(info.key))
            notices.push_back("Migrated deprecated setting: " + info.key);
        } else if (numos::formatSetting(after, info) != numos::formatSetting(before, info))
          atmosphere[info.key] = numos::formatSetting(after, info);
      }
#else
      (void)settings;
      (void)notices;
#endif
    }
    std::string_view trim(std::string_view text) {
      const auto start = text.find_first_not_of(" \t\r");
      if (start == text.npos)
        return {};
      return text.substr(start, text.find_last_not_of(" \t\r") - start + 1);
    }
    const std::vector<Entry> &registry() {
      static const std::vector<Entry> entries = [] {
        std::vector<Entry> result;
#define FIELD(member) [](auto &s) -> auto & { return s.member; }
#define TRACE(member, low, high)                                                                             \
  result.push_back(scalar("rtx.native.pathtrace." #member, FIELD(trace.member), low, high))
        result.push_back(choices("rtx.native.backend", FIELD(backend), {"raster", "pathtrace", "forwardplus"}));
        result.push_back({"rtx.native.forward.samples", [](const Settings &s) { return number(s.forward.samples); },
                          [](Settings &s, std::string_view text) {
                            unsigned value;
                            if (!readNumber(text, value) || (value != 1 && value != 2 && value != 4)) return false;
                            s.forward.samples = value;
                            return true;
                          }});
        result.push_back({"rtx.native.forward.shadowResolution", [](const Settings &s) { return number(s.forward.shadowResolution); },
                          [](Settings &s, std::string_view text) {
                            unsigned value;
                            if (!readNumber(text, value) || value < 64 || value > 4096 || (value & (value-1))) return false;
                            s.forward.shadowResolution = value;
                            return true;
                          }});
        result.push_back(scalar("rtx.native.forward.shadowDistance", FIELD(forward.shadowDistance), 1, 10000));
        result.push_back(scalar("rtx.native.forward.shadowBias", FIELD(forward.shadowBias), 0, .1));
        result.push_back(scalar("rtx.native.forward.sceneScale", FIELD(forward.sceneScale), .0001, 1000));
        result.push_back(scalar("rtx.native.forward.ambient", FIELD(forward.ambient), 0, 100));
        result.push_back(scalar("rtx.native.forward.exposure", FIELD(forward.exposure), .0001, 10000));
        result.push_back(scalar("rtx.native.forward.prism", FIELD(forward.prism), 0, 1));
        result.push_back(scalar("rtx.native.forward.gamma22", FIELD(forward.gamma22), 0, 1));
        result.push_back(scalar("rtx.native.forward.autoExposure", FIELD(forward.autoExposure), 0, 1));
        result.push_back(scalar("rtx.native.forward.autoExposureTarget", FIELD(forward.autoExposureTarget), .02, .6));
        result.push_back(scalar("rtx.native.forward.autoExposureSpeed", FIELD(forward.autoExposureSpeed), .1, 16));
        result.push_back(scalar("rtx.native.forward.autoExposureCentre", FIELD(forward.autoExposureCentre), 0, 1));
        result.push_back(scalar("rtx.native.forward.autoExposureMinEv", FIELD(forward.autoExposureMinEv), -24, 0));
        result.push_back(scalar("rtx.native.forward.autoExposureMaxEv", FIELD(forward.autoExposureMaxEv), 0, 24));
        result.push_back(scalar("rtx.native.forward.clusterLights", FIELD(forward.clusterLights), 0, 1024));
        result.push_back(scalar("rtx.native.forward.debugView", FIELD(forward.debugView),
                                0, uint32_t(forward::LightingView::TotalDiffuse)));
        result.push_back(scalar("rtx.native.forward.lightCutoff", FIELD(forward.lightCutoff), .000001, 10));
        result.push_back(scalar("rtx.native.forward.shadows", FIELD(forward.shadows), 0, 1));
        result.push_back(scalar("rtx.native.forward.localShadows", FIELD(forward.localShadows), 0, 1));
        result.push_back(scalar("rtx.native.forward.depthPrepass", FIELD(forward.depthPrepass), 0, 1));
        result.push_back(scalar("rtx.native.forward.opaqueOcclusionCulling", FIELD(forward.opaqueOcclusionCulling), 0, 1));
        result.push_back(scalar("rtx.native.forward.staticDepthBatch", FIELD(forward.staticDepthBatch), 0, 1));
        result.push_back(scalar("rtx.native.forward.bicubicLightmaps", FIELD(forward.bicubicLightmaps), 0, 1));
        result.push_back(scalar("rtx.native.forward.localShadowLights", FIELD(forward.localShadowLights), 0, 24));
        result.push_back(scalar("rtx.native.forward.localShadowDistance", FIELD(forward.localShadowDistance), .1, 10000));
        result.push_back(scalar("rtx.native.forward.localShadowBias", FIELD(forward.localShadowBias), 0, .1));
          result.push_back(scalar("rtx.native.forward.localShadowFade", FIELD(forward.localShadowFade), 0, 10));
        result.push_back({"rtx.native.forward.localShadowResolution", [](const Settings &s) { return number(s.forward.localShadowResolution); },
                          [](Settings &s, std::string_view text) {
                            unsigned value;
                            if (!readNumber(text, value) || value < 64 || value > 1024 || (value & (value-1))) return false;
                            s.forward.localShadowResolution = value;
                            return true;
                          }});
        result.push_back(scalar("rtx.native.forward.ssr", FIELD(forward.ssr), 0, 1));
        result.push_back(scalar("rtx.native.forward.authoredReflectionFallback", FIELD(forward.authoredReflectionFallback), 0, 1));
        result.push_back(scalar("rtx.native.forward.water", FIELD(forward.water), 0, 1));
        result.push_back(scalar("rtx.native.forward.waterDistance", FIELD(forward.waterDistance), .1, 10000));
        result.push_back(scalar("rtx.native.forward.waterThickness", FIELD(forward.waterThickness), .001, 10));
        result.push_back(scalar("rtx.native.forward.rtReflections", FIELD(forward.rtReflections), 0, 1));
        result.push_back(scalar("rtx.native.forward.rtGI", FIELD(forward.rtGI), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakedDirectWithLiveGI", FIELD(forward.bakedDirectWithLiveGI), 0, 1));
        result.push_back(scalar("rtx.native.forward.splitCascades", FIELD(forward.splitCascades), 0, 1));
        result.push_back(scalar("rtx.native.forward.cascadeSpacing", FIELD(forward.cascadeSpacing), .005, 1));
        result.push_back(scalar("rtx.native.forward.cascadeRayStride", FIELD(forward.cascadeRayStride), 1, 8));
        result.push_back(scalar("rtx.native.forward.cascadeLodCells", FIELD(forward.cascadeLodCells), 12, 96));
        result.push_back(scalar("rtx.native.forward.cascadeAccumulation", FIELD(forward.cascadeAccumulation), 0, 1));
        result.push_back(scalar("rtx.native.forward.rtLocalShadows", FIELD(forward.rtLocalShadows), 0, 1));
        result.push_back(scalar("rtx.native.forward.rtShadowLights", FIELD(forward.rtShadowLights), 1, 64));
        result.push_back(scalar("rtx.native.forward.rtSunShadows", FIELD(forward.rtSunShadows), 0, 1));
        result.push_back(scalar("rtx.native.forward.rtGISamples", FIELD(forward.rtGISamples), 1, 64));
        result.push_back(scalar("rtx.native.forward.rtGIBounces", FIELD(forward.rtGIBounces), 1, 8));
        result.push_back(scalar("rtx.native.forward.rtGIDistance", FIELD(forward.rtGIDistance), .1, 10000));
        result.push_back(scalar("rtx.native.forward.rtReflectionDistance", FIELD(forward.rtReflectionDistance), .1, 10000));
        result.push_back(scalar("rtx.native.forward.rtReflectionBounces", FIELD(forward.rtReflectionBounces), 1, 8));
        result.push_back({"rtx.native.forward.rtTextureResolution", [](const Settings &s) { return number(s.forward.rtTextureResolution); },
                          [](Settings &s, std::string_view text) {
                            unsigned value;
                            if (!readNumber(text, value) || value < 16 || value > 1024 || (value & (value-1))) return false;
                            s.forward.rtTextureResolution = value;
                            return true;
                          }});
        result.push_back({"rtx.native.forward.ssrScale", [](const Settings &s) { return number(s.forward.ssrScale); },
                          [](Settings &s, std::string_view text) {
                            unsigned value;
                            if (!readNumber(text, value) || (value != 1 && value != 2 && value != 4)) return false;
                            s.forward.ssrScale = value;
                            return true;
                          }});
        result.push_back(scalar("rtx.native.forward.ssrSteps", FIELD(forward.ssrSteps), 16, 512));
        result.push_back(scalar("rtx.native.forward.ssrDistance", FIELD(forward.ssrDistance), .1, 10000));
        result.push_back(scalar("rtx.native.forward.ssrThickness", FIELD(forward.ssrThickness), .001, 10));
        result.push_back(scalar("rtx.native.forward.ssrRoughness", FIELD(forward.ssrRoughness), .05, 1));
        result.push_back(scalar("rtx.native.forward.bake", FIELD(forward.baking.enabled), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakeCache", FIELD(forward.baking.diskCache), 0, 1));
        result.push_back(scalar("rtx.native.forward.lightmapDenoise", FIELD(forward.baking.denoiseLightmaps), 0, 1));
        result.push_back(scalar("rtx.native.forward.lightmapModels", FIELD(forward.baking.modelLightmaps), 0, 1));
        result.push_back(scalar("rtx.native.forward.styledIndirect", FIELD(forward.baking.styledIndirect), 0, 1));
        result.push_back(scalar("rtx.native.forward.experimentalGroupedStyledDirect", FIELD(forward.baking.groupedStyledDirect), 0, 1));
        result.push_back(scalar("rtx.native.forward.styleStorageMiB", FIELD(forward.baking.styleStorageMiB), 1, 512));
        result.push_back(scalar("rtx.native.forward.bakeDirectDiffuse", FIELD(forward.baking.directDiffuse), 0, 1));
        result.push_back(scalar("rtx.native.forward.experimentalAggregateDiffuse",
                                FIELD(forward.baking.aggregateDiffuse), 0, 1));
        result.push_back(scalar("rtx.native.forward.experimentalSelectedBakedLights",
                                FIELD(forward.selectedBakedLights), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakedLighting",
                                FIELD(forward.bakedLighting), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakedHighlightLights",
                                FIELD(forward.bakedHighlightLights), 0, 32));
        result.push_back(scalar("rtx.native.forward.bakedHighlightFade",
                                FIELD(forward.bakedHighlightFade), 0, 10));
        result.push_back(scalar("rtx.native.forward.experimentalFullyBakedLights",
                                FIELD(forward.baking.fullyBakedLights), 0, 1));
        result.push_back(scalar("rtx.native.forward.experimentalBakedGeometryLights",
                                FIELD(forward.baking.bakedGeometryLights), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakeSunAntialiasing", FIELD(forward.baking.antialiasSun), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakeSpacing", FIELD(forward.baking.spacing), .1, 100));
        result.push_back(scalar("rtx.native.forward.bakeProbes", FIELD(forward.baking.maxProbes), 64, 1048576));
        result.push_back(scalar("rtx.native.forward.probeRelocation", FIELD(forward.baking.relocateProbes), 0, 1));
        result.push_back(scalar("rtx.native.forward.bakeSamples", FIELD(forward.baking.samples), 64, 8192));
        result.push_back(scalar("rtx.native.forward.bakeProbeSamples", FIELD(forward.baking.probeSamples), 0, 8192));
        result.push_back(scalar("rtx.native.forward.bakeBounces", FIELD(forward.baking.bounces), 1, 8));
        result.push_back(scalar("rtx.native.forward.bakeBatch", FIELD(forward.baking.batch), 1, 1024));
        result.push_back(scalar("rtx.native.forward.bakeGpuBudget", FIELD(forward.baking.gpuBudgetMs), 0, 16));
        result.push_back(scalar("rtx.native.forward.lightmapLuxelSize", FIELD(forward.baking.lightmapLuxelSize), .01, 16));
        result.push_back(scalar("rtx.native.forward.lightmapFitBudget", FIELD(forward.baking.lightmapFitBudget), 0, 1));
        result.push_back(scalar("rtx.native.forward.lightmapTexels", FIELD(forward.baking.lightmapTexels), 65536, 16777216));
        result.push_back({"rtx.native.forward.lightmapPageSize",
            [](const Settings &s) { return number(s.forward.baking.lightmapPageSize); },
            [](Settings &s, std::string_view text) {
              unsigned value;
              if (!readNumber(text, value) || value < 64 || value > 4096 || (value & (value - 1))) return false;
              s.forward.baking.lightmapPageSize = value;
              return true;
            }});
        result.push_back(scalar("rtx.native.forward.reflectionDetailTolerance", FIELD(forward.baking.reflectionDetailTolerance), 0, 2));
        result.push_back(scalar("rtx.native.forward.reflectionProbes", FIELD(forward.baking.reflectionProbes), 0, 64));
        result.push_back({"rtx.native.forward.reflectionResolution",
            [](const Settings &s) { return number(s.forward.baking.reflectionResolution); },
            [](Settings &s, std::string_view text) {
              unsigned value;
              if (!readNumber(text, value) || value < 8 || value > 512 || (value & (value - 1)))
                return false;
              s.forward.baking.reflectionResolution = value;
              return true;
            }});
        result.push_back({"rtx.native.forward.bakeTextureResolution",
          [](const Settings &s) { return number(s.forward.baking.textureResolution); },
            [](Settings &s, std::string_view text) {
            unsigned value;
              if (!readNumber(text, value) || value < 16 || value > 1024 || (value & (value - 1)))
                return false;
              s.forward.baking.textureResolution = value;
              return true;
          }});
        result.push_back({"rtx.native.vsync", [](const Settings &s) { return number(s.vsync); },
                          [](Settings &s, std::string_view value) {
                            std::string lower(value);
                            for (auto &c : lower)
                              if (c >= 'A' && c <= 'Z')
                                c += 'a' - 'A';
                            if (lower != "0" && lower != "1" && lower != "true" && lower != "false")
                              return false;
                            s.vsync = lower == "1" || lower == "true";
                            return true;
                          }});
        result.push_back(
            choices("rtx.native.pathtrace.upscaler", FIELD(trace.upscaler), {"off", "auto", "fsr31", "dlss", "xess"}));
        result.push_back(
            choices("rtx.native.pathtrace.dlssRayReconstruction", FIELD(trace.dlssRayReconstruction), {"0", "1"}));
        result.push_back(choices("rtx.native.pathtrace.dlssRayReconstructionModel",
                                 FIELD(trace.dlssRayReconstructionModel), {"transformer", "cnn"}));
        result.push_back(choices("rtx.native.pathtrace.dlssRayReconstructionPresetOverride",
                                 FIELD(trace.dlssRayReconstructionPresetOverride), {"0", "1"}));
        result.push_back(choices("rtx.native.pathtrace.dlssRayReconstructionPreset",
                                 FIELD(trace.dlssRayReconstructionPreset), {"default", "A", "B", "C", "D", "E", "F"}));
        result.push_back(
            choices("rtx.native.pathtrace.primaryVisibility", FIELD(trace.rasterPrimary), {"ray", "raster"}));
        result.push_back(choices("rtx.native.pathtrace.denoiser", FIELD(trace.denoiser), {"off", "reblur-sh"}));
        result.push_back(choices("rtx.native.pathtrace.fsrQuality", FIELD(trace.fsrQuality),
                                 {"native-aa", "quality", "balanced", "performance", "ultra-performance"}));
        result.push_back(choices("rtx.native.pathtrace.dlssQuality", FIELD(trace.dlssQuality),
                                 {"native-aa", "quality", "balanced", "performance", "ultra-performance"}));
        result.push_back(choices("rtx.native.pathtrace.xessQuality", FIELD(trace.xessQuality),
                                 {"native-aa", "ultra-quality-plus", "ultra-quality", "quality", "balanced",
                                  "performance", "ultra-performance"}));
        TRACE(samples, 1, 16);
        TRACE(bounces, 0, 16);
        TRACE(russianRoulette, 0, 1);
        TRACE(rouletteMinBounces, 1, 16);
        TRACE(accumulate, 0, 1);
        TRACE(sigma, 0, 1);
        TRACE(blueNoiseShadows, 0, 1);
        TRACE(blueNoiseLocalLights, 0, 1);
        TRACE(blueNoiseSky, 0, 1);
        TRACE(prism, 0, 1);
        result.push_back(
            choices("rtx.native.pathtrace.prismPrimaries", FIELD(trace.prismPrimaries), {"openremix", "bt709"}));
        TRACE(autoExposure, 0, 1);
        TRACE(exposure, .05, 8);
        TRACE(autoExposureTarget, .02, .6);
        TRACE(autoExposureSpeed, .1, 16);
        TRACE(autoExposureCentre, 0, 1);
        TRACE(autoExposureMinEv, -24, 0);
        TRACE(autoExposureMaxEv, 0, 24);
        TRACE(autoExposureNightStops, -8, 4);
        TRACE(autoExposureSky, 0, 1);
        TRACE(emissiveDisplayLevel, 0, 64);
        TRACE(bloom, 0, 1);
        TRACE(bloomIntensity, 0, 1);
        TRACE(bloomRadius, 0, 1);
        TRACE(contrast, 0, 1);
        TRACE(contrastAmount, .5, 2);
        TRACE(backdrop, 0, 1);
        TRACE(chromaticAberration, 0, 1);
        TRACE(chromaticAberrationAmount, 0, .02);
        TRACE(convolutionBloom, 0, 1);
        TRACE(convolutionBlend, 0, 1);
        TRACE(convolutionThreshold, 0, 1e4);
        TRACE(convolutionKnee, 0, 1);
        TRACE(convolutionLimit, 0, 1e6);
        TRACE(convolutionSize, .05, 16);
        TRACE(convolutionContrast, .05, 4);
        TRACE(convolutionQuality, 0, 2);
        TRACE(convolutionBlades, 0, 32);
        TRACE(convolutionRoundness, 0, 1);
        TRACE(convolutionRotation, -360, 360);
        TRACE(convolutionVanes, 0, 16);
        TRACE(convolutionVaneWidth, 0, 1);
        TRACE(convolutionDust, 0, 1);
        TRACE(convolutionSeed, 0, 16777215);
        TRACE(convolutionDispersion, 0, 8);
        TRACE(convolutionSteps, 1, 256);
        TRACE(convolutionKernelIsAperture, 0, 1);
        TRACE(convolutionSkyMask, 0, 1);
        result.push_back({"rtx.native.pathtrace.convolutionKernelPath",
                          [](const Settings &s) { return s.trace.convolutionKernelPath; },
                          [](Settings &s, std::string_view text) {
                            s.trace.convolutionKernelPath = std::string(text);
                            return true;
                          }});
        TRACE(motionBlur, 0, 1);
        TRACE(motionBlurShutter, 0, 1);
        TRACE(motionBlurSamples, 3, 64);
        TRACE(motionBlurViewModelOnly, 0, 1);
        TRACE(localLights, 0, 1);
        TRACE(torchLights, 0, 1);
        TRACE(emissiveLights, 0, 1);
        TRACE(emissiveClusterSize, 1, 64);
        TRACE(lightPowerExponent, .25, 1);
        TRACE(rayOffset, 4, 1024);
        TRACE(contactGap, 0, .05);
        TRACE(shadowTerminatorSoften, 0, 1);
        TRACE(shadowTerminatorLift, 0, 1);
        TRACE(shadowTerminatorMaxArea, 0, 10);
        TRACE(shadowTerminatorMaxLength, 0, 1);
        TRACE(emissiveSpecularRoughness, 0, .45);
        TRACE(diffuseUnderReflection, 0, 1);
        TRACE(adaptiveLocalSampling, 0, 1);
        TRACE(stabilizeEmissiveLighting, 0, 1);
        TRACE(emissiveSolidAngleSampling, 0, 1);
        TRACE(freezeEmissiveRadiance, 0, 1);
        TRACE(emissiveCandidates, 1, 8);
        TRACE(emissiveCandidateBudget, 0, 128);
        TRACE(sphereCandidates, 1, 8);
        TRACE(separateLocalLighting, 0, 3);
        TRACE(localFireflyFilter, 0, 1);
        TRACE(localDenoiser, 0, 1);
        TRACE(localGuiding, 0, 1);
        TRACE(localGuideCellSize, .05, 100);
        TRACE(localAntilagSigma, .1, 16);
        TRACE(localAntilagSensitivity, .1, 16);
        TRACE(localHistoryFrames, 2, 64);
        TRACE(localHistoryConfidence, 0, 1);
        TRACE(movingShadowBlur, .01, 1);
        TRACE(translucentIndirect, 0, 1);
        TRACE(skipBlendedSecondaryRays, 0, 1);
        TRACE(precompileConfigurations, 0, 1);
        TRACE(viewModel, 0, 1);
        TRACE(viewModelScale, .05f, 1);
        TRACE(primarySurfaceReplacement, 0, 1);
        TRACE(translucentPsr, 0, 1);
        TRACE(sheetLocalLights, 0, 1);
        TRACE(layerReuse, 0, 1);
        TRACE(shortSheetPaths, 0, 1);
        TRACE(sceneScale, .0001, 1000);
        TRACE(lightVisibilityCulling, 0, 1);
        TRACE(cameraBackFaceCulling, 0, 1);
        TRACE(solidBackFaces, 0, 2);
        TRACE(cameraVisibilityCulling, 0, 1);
        TRACE(restir, 0, 1);
        TRACE(regir, 0, 1);
        TRACE(regirCellSize, .125f, 16);
        TRACE(sparseRendering, 0, 1);
        TRACE(sheetTiles, 0, 1);
        TRACE(sheetResolve, 0, 1);
        TRACE(sheetPathQueue, 0, 1);
        TRACE(sparseAdaptiveRate, 0, 1);
        TRACE(sparseSamplingRate, .0625f, 1);
        TRACE(sparseResolutionExponent, 0, 1);
        TRACE(sparseQuality, 0, 1);
        TRACE(sparseMaxRate, .0625f, 1);
        TRACE(volumetrics, 0, 1);
        TRACE(volumetricOverride, 0, 1);
        TRACE(volumetricHalfResolution, 0, 1);
        TRACE(volumetricRaster, 0, 1);
        TRACE(volumetricRasterBrightness, 0, 1000);
        TRACE(volumetricFogDensityScale, 0, 100);
        TRACE(volumetricRasterLights, 0, 64);
        TRACE(volumetricRasterShadowSize, 16, 256);
        TRACE(volumetricRasterSteps, 1, 64);
        TRACE(volumetricRasterSoftLights, 0, 128);
        TRACE(volumetricRasterSoftSize, 4, 256);
        TRACE(volumetricRasterSoftSteps, 1, 64);
        TRACE(volumetricRasterSkySize, 16, 1024);
        TRACE(volumetricRasterGlowLights, 0, 1);
        TRACE(volumetricRasterGlowEmissive, 0, 1);
        TRACE(volumetricRasterGlowSun, 0, 1);
        TRACE(volumetricRasterGlowSky, 0, 1);
        TRACE(volumetricRasterClearSky, 0, 1);
        TRACE(volumetricRasterTemporal, 0, 1);
        TRACE(volumetricRasterBudget, 0, 1024);
        TRACE(volumetricRasterNoise, 0, 1);
        TRACE(volumetricRasterNoiseSunScale, 0, 1000);
        TRACE(volumetricRasterNoiseScale, .1f, 1000);
        TRACE(volumetricRasterNoiseSpeed, 0, 100);
        TRACE(volumetricRasterNoiseDirection, 0, 360);
        TRACE(volumetricRasterNoiseDistance, 1, 2000);
        TRACE(volumetricRasterNoiseSteps, 1, 16);
        TRACE(volumetricRasterNoiseOctaves, 1, 6);
        TRACE(volumetricRasterNoiseWarp, 0, 4);
        TRACE(volumetricRasterNoiseWarpSpeed, 0, 100);
        TRACE(volumetricRasterSunSize, 64, 2048);
        TRACE(volumetricRasterSunSteps, 1, 64);
        TRACE(volumetricRasterSunExtent, 1, 10000);
        TRACE(volumetricDistance, .01f, 100000);
        TRACE(volumetricHeightFalloff, 0, 100000);
        TRACE(volumetricBaseHeight, -100000, 100000);
        TRACE(volumetricUpAxis, 0, 3);
        TRACE(volumetricScattering, 0, 100);
        TRACE(volumetricSunScale, 0, 16);
        TRACE(volumetricLightScale, 0, 16);
        TRACE(volumetricEmissiveScale, 0, 16);
        TRACE(volumetricSkyScale, 0, 16);
        TRACE(volumetricIndirect, 0, 1);
        TRACE(volumetricMaxDistance, 1, 100000);
        TRACE(volumetricCellSize, .02f, 16);
        TRACE(volumetricCells, 16, 96);
        TRACE(volumetricLevels, 1, 6);
        TRACE(volumetricUpdateInterval, 1, 64);
        TRACE(volumetricHistory, 1, 256);
        TRACE(volumetricSteps, 1, 64);
        TRACE(orca, 0, 1);
        TRACE(orcaTile, 2, 8);
        TRACE(orcaCellSize, .01f, 4);
        TRACE(orcaLevels, 1, 8);
        TRACE(orcaMinSamples, 1, 64);
        TRACE(orcaMaxError, 0, 4);
        TRACE(indirectHistoryFrames, 0, 63);
        TRACE(skySamples, 1, 16);
        TRACE(sheetSkySamples, 1, 16);
        TRACE(sheetLocalSamples, 1, 16);
        TRACE(sheetPathRoulette, 0, 1);
        TRACE(skyGuiding, 0, 1);
        TRACE(skyGuideCellSize, .05, 100);
        TRACE(skyGuideShare, 0, .95);
        TRACE(taaMotionRate, .05, 1);
        TRACE(movingGradients, 0, 1);
        TRACE(movingLightTolerance, .001, 10);
        TRACE(movingLightScale, .01, 1000);
        TRACE(movingGradientNoise, 0, 100);
        TRACE(movingHistoryStart, 0, 1000);
        TRACE(movingHistoryEnd, 0, 1000);
        TRACE(movingIndirectHistory, 0, 1);
        TRACE(movingNeighborHistory, 0, 1);
        TRACE(movingLocalHistory, 0, 1);
        TRACE(restirCandidates, 1, 32);
        TRACE(restirSpatialSamples, 0, 8);
        TRACE(restirDisocclusionSamples, 0, 8);
        TRACE(restirBoilingFilter, 0, 1);
        TRACE(restirSpatialRadius, 1, 100);
        TRACE(restirTemporalHistory, 0, 64);
        TRACE(restirInitialVisibility, 0, 1);
        TRACE(restirPermutation, 0, 1);
        TRACE(localSamples, 1, 16);
        TRACE(shadowDebug, 0, 2);
        TRACE(debugView, 0, 24);
        TRACE(taa, 0, 1);
        TRACE(waterIndirectReuse, 0, 1);
        TRACE(caustics, 0, 1);
        TRACE(causticsStrength, 0, 1);
        TRACE(causticsContrast, 0, 7.96875);
        TRACE(causticsDepth, 0, 100);
        TRACE(waterWaves, 0, 1);
        TRACE(waterWavePlayer, 0, 1);
        TRACE(waterWaveCell, .005, .5);
        TRACE(waterWaveStrength, 0, 4);
        TRACE(waterWaveDamping, 0, 10);
        TRACE(waterFoam, 0, 2);
        TRACE(waterSpray, 0, 2);
        TRACE(waterShore, 0, 3);
        TRACE(waterShoreTerrain, 0, 1);
        TRACE(blood, 0, 1);
        TRACE(bloodFly, 0, 1);
        TRACE(bloodRun, 0, 1);
        TRACE(bloodAmount, 0, 4);
        TRACE(bloodDrySeconds, 1, 600);
        TRACE(bloodTexel, 1, 8);
        TRACE(bloodTiles, 16, 1024);
        TRACE(iridescence, 0, 1);
        TRACE(subsurface, 0, 1);
        result.push_back(
            scalar("rtx.subsurface.enableDiffusionProfile", FIELD(trace.subsurfaceDiffusionProfile), 0, 1));
        result.push_back(scalar("rtx.subsurface.enableThinOpaque", FIELD(trace.subsurfaceThinOpaque), 0, 1));
        result.push_back(scalar("rtx.subsurface.enableTextureMaps", FIELD(trace.subsurfaceTextureMaps), 0, 1));
        result.push_back(scalar("rtx.subsurface.enableTransmission", FIELD(trace.subsurfaceTransmission), 0, 1));
        result.push_back(
            scalar("rtx.subsurface.diffusionProfileScale", FIELD(trace.subsurfaceProfileScale), .001, 1000));
        result.push_back(
            scalar("rtx.subsurface.surfaceThicknessScale", FIELD(trace.subsurfaceThicknessScale), 0, 1000));
        // SCCR displacement: RTX Remix's rtx.displacement.* names. The mode
        // takes RTX Remix's numbers or names.
        result.push_back({"rtx.displacement.mode",
                          [](const Settings &s) { return number(s.trace.displacement.mode); },
                          [](Settings &s, std::string_view text) {
                            static const std::string_view names[] = {"Off", "RaymarchPOM", "QuadtreePOM", "SCCR"};
                            for (uint32_t i = 0; i < 4; ++i)
                              if (text == names[i]) {
                                s.trace.displacement.mode = i;
                                return true;
                              }
                            unsigned value;
                            if (!readNumber(text, value) || value > 3)
                              return false;
                            s.trace.displacement.mode = value;
                            return true;
                          }});
#define DISPLACEMENT(member, low, high)                                                                      \
  result.push_back(scalar("rtx.displacement." #member, FIELD(trace.displacement.member), low, high))
        DISPLACEMENT(enableDirectLighting, 0, 1);
        DISPLACEMENT(enableIndirectLighting, 0, 1);
        DISPLACEMENT(enableIndirectHit, 0, 1);
        DISPLACEMENT(enablePSR, 0, 1);
        DISPLACEMENT(displacementFactor, 0, 100);
        DISPLACEMENT(displacementInFactor, 0, 100);
        DISPLACEMENT(displacementOutFactor, 0, 100);
        DISPLACEMENT(maxIterations, 1, 1024);
        DISPLACEMENT(coneSteps, 0, 255);
        DISPLACEMENT(binarySteps, 0, 32);
        DISPLACEMENT(coneShadowSteps, 0, 255);
        DISPLACEMENT(enableStepLod, 0, 1);
        DISPLACEMENT(stepLodScale, 0, 16);
        DISPLACEMENT(enableStableFrame, 0, 1);
        DISPLACEMENT(enableCurvatureCorrection, 0, 1);
        DISPLACEMENT(curvatureScale, 0, 8);
        DISPLACEMENT(enableWorldUnitDepth, 0, 1);
        DISPLACEMENT(referenceWorldUnitsPerUv, 0, 1e7);
        DISPLACEMENT(zeroPlane, -1, 1);
        DISPLACEMENT(maxWorldUnitDepthScale, 1, 1024);
        DISPLACEMENT(indirectShadowSteps, 0, 255);
        DISPLACEMENT(indirectShadowFootprintScale, 0, 64);
        DISPLACEMENT(enableDepthOffset, 0, 1);
        DISPLACEMENT(coneMap.enable, 0, 1);
        DISPLACEMENT(coneMap.quality, 0, 1);
        DISPLACEMENT(coneMap.maxResolution, 1, 16384);
        DISPLACEMENT(coneMap.nearRadius, 1, 32);
        DISPLACEMENT(coneMap.rayStepsPerCandidate, 0, 64);
        DISPLACEMENT(coneMap.enableDiskCache, 0, 1);
        result.push_back({"rtx.displacement.coneMap.cachePath",
                          [](const Settings &s) { return s.trace.displacement.coneMap.cachePath; },
                          [](Settings &s, std::string_view text) {
                            s.trace.displacement.coneMap.cachePath = std::string(text);
                            return true;
                          }});
        DISPLACEMENT(coneMap.cacheMaxMB, 0, 1048576);
        DISPLACEMENT(shell.enable, 0, 1);
        DISPLACEMENT(shell.maxDistance, 0, 1e9);
        DISPLACEMENT(shell.maxPrisms, 1, 255);
        DISPLACEMENT(shell.maxSteps, 1, 65535);
        DISPLACEMENT(shell.foldGuard, 0, 1);
        DISPLACEMENT(shell.shadows, 0, 1);
        DISPLACEMENT(shell.maxShadowPrisms, 0, 255);
        DISPLACEMENT(shell.weldEpsilon, 0, .1);
        DISPLACEMENT(shell.maxMB, 0, 65536);
        DISPLACEMENT(shell.buildTrianglesPerFrame, 1, 100000000);
#undef DISPLACEMENT
        TRACE(translucencyDenoiser, 0, 1);
        TRACE(translucencyReuse, 0, 1);
        TRACE(pbrLocalReuse, 0, 1);
        TRACE(validation, 0, 1);
        TRACE(sharc, 0, 1);
        TRACE(sharcDebug, 0, 1);
        TRACE(sharcCapacityLog2, 16, 22);
        TRACE(sharcDownscale, 1, 16);
        TRACE(sharcSceneScale, 1, 200);
        TRACE(sharcAccumulationFrames, 1, 1024);
        TRACE(sharcStaleFrames, 8, 1024);
        TRACE(sharcMotionFrames, 1, 1024);
        TRACE(sharcFireflyClamp, 0, 1000);
        TRACE(sharcMaxUpdatePaths, 0, 16777216);
        TRACE(sharcDynamicSurfaces, 0, 1);
        TRACE(sharcGlossySurfaces, 0, 1);
        TRACE(sharcFootprintTest, 0, 1);
        TRACE(sharcAdditiveLayers, 0, 1);
        TRACE(rayPortalTeleports, 0, 8);
        TRACE(rayPortalLightTeleports, 0, 8);
        TRACE(rayPortalExitOffset, 0, 100);
        TRACE(sky, 0, 1);
        TRACE(forceRebuild, 0, 1);
        TRACE(fsrSharpness, 0, 1);
        TRACE(lightingScale, 1, 4);
        TRACE(lightingScaleDebug, 0, 5);
        TRACE(lightingScaleFrames, 0, 32);
        TRACE(localDirectClamp, 0, 1000000);
        TRACE(indirectClamp, 0, 1000000);
        TRACE(relativeClamps, 0, 1);
        TRACE(localIntensity, 0, 100);
        TRACE(softSphereLights, 0, 1);
        TRACE(playerModelShadows, 0, 1);
        result.push_back(scalar("rtx.native.pathtrace.localRange", FIELD(trace.localRange), 0, 1024, .01));
        result.push_back(
            scalar("rtx.native.pathtrace.sunAngularDiameter", FIELD(trace.sunAngularDiameter), 0, 10, 0, true));
        TRACE(overrideLight, 0, 1);
        TRACE(lightIntensity, 0, 20);
        TRACE(hardwareFaceCulling, 0, 1);
        TRACE(combinedTlas, 0, 1);
        TRACE(shadowEarlyOut, 0, 1);
        TRACE(wavefrontIndirect, 0, 1);
        TRACE(wavefrontBounces, 1, 16);
        TRACE(wavefrontShadowQueue, 0, 1);
        TRACE(wavefrontLocalQueue, 0, 1);
        TRACE(wavefrontPeelQueue, 0, 1);
        TRACE(splitPrimary, 0, 1);
        TRACE(traversalDebug, 0, 2);
        TRACE(shadowMicromap2State, 0, 2);
        TRACE(opacityMicromaps, 0, 1);
        TRACE(opacityMicromapLevel, 1, 8);
        TRACE(neuralUplift, 0, 1);
        TRACE(neuralUpliftPasses, 1, 7);
        TRACE(neuralUpliftPreset, 0, 7);
        TRACE(neuralUpliftStyle, 0, 2);
        TRACE(neuralUpliftIntensity, 0, 1);
        TRACE(neuralUpliftStyleStrength, 0, 1);
        TRACE(neuralUpliftLocalStructureStrength, 0, 2);
        result.push_back(scalar("rtx.native.pathtrace.neuralUpliftSkinStructureStrength",
                                FIELD(trace.neuralUpliftSkinStructureStrength), 0, 2, 0, true));
        TRACE(neuralUpliftAutoMask, 0, 1);
        TRACE(neuralUpliftDepthInverted, 0, 1);
        TRACE(neuralUpliftMotionVectorScale, 0.01, 10);
        TRACE(neuralUpliftFeatureId, 0, 63);
        TRACE(neuralUpliftBypassCallerCheck, 0, 1);
        // Compatibility aliases for rtx.neuralUplift.*
        result.push_back(scalar("rtx.neuralUplift.enable", FIELD(trace.neuralUplift), 0, 1));
        result.push_back(scalar("rtx.neuralUplift.passes", FIELD(trace.neuralUpliftPasses), 1, 7));
        result.push_back(scalar("rtx.neuralUplift.preset", FIELD(trace.neuralUpliftPreset), 0, 7));
        result.push_back(scalar("rtx.neuralUplift.style", FIELD(trace.neuralUpliftStyle), 0, 2));
        result.push_back(scalar("rtx.neuralUplift.intensity", FIELD(trace.neuralUpliftIntensity), 0, 1));
        result.push_back(scalar("rtx.neuralUplift.styleStrength", FIELD(trace.neuralUpliftStyleStrength), 0, 1));
        result.push_back(
            scalar("rtx.neuralUplift.localStructureStrength", FIELD(trace.neuralUpliftLocalStructureStrength), 0, 2));
        result.push_back(scalar("rtx.neuralUplift.skinStructureStrength",
                                FIELD(trace.neuralUpliftSkinStructureStrength), 0, 2, 0, true));
        result.push_back(scalar("rtx.neuralUplift.autoMask", FIELD(trace.neuralUpliftAutoMask), 0, 1));
        result.push_back(scalar("rtx.neuralUplift.depthInverted", FIELD(trace.neuralUpliftDepthInverted), 0, 1));
        result.push_back(
            scalar("rtx.neuralUplift.motionVectorScale", FIELD(trace.neuralUpliftMotionVectorScale), 0.01, 10));
        result.push_back(scalar("rtx.neuralUplift.featureId", FIELD(trace.neuralUpliftFeatureId), 0, 63));
        result.push_back(
            scalar("rtx.neuralUplift.bypassCallerCheck", FIELD(trace.neuralUpliftBypassCallerCheck), 0, 1));
        for (size_t i = 0; i < 3; ++i) {
          result.push_back(scalar(
              "rtx.native.pathtrace.lightDirection." + std::string(1, "xyz"[i]),
              [i](auto &s) -> auto & { return s.trace.lightDirection[i]; }, -1, 1));
          result.push_back(scalar(
              "rtx.native.pathtrace.lightColor." + std::string(1, "rgb"[i]),
              [i](auto &s) -> auto & { return s.trace.lightColor[i]; }, 0, 1));
          result.push_back(scalar(
              "rtx.native.pathtrace.volumetricColor." + std::string(1, "rgb"[i]),
              [i](auto &s) -> auto & { return s.trace.volumetricColor[i]; }, 0, 1));
          result.push_back(scalar(
              "rtx.native.pathtrace.backdropColor." + std::string(1, "rgb"[i]),
              [i](auto &s) -> auto & { return s.trace.backdropColor[i]; }, 0, 1));
        }
        for (size_t i = 0; i < 4; ++i)
          result.push_back(scalar(
              "rtx.native.clearColor." + std::string(1, "rgba"[i]), [i](auto &s) -> auto & { return s.clearColor[i]; },
              0, 1));
        result.push_back(scalar("rtx.native.textures.keepCompressed", FIELD(compressedTextures), 0, 1));
        result.push_back(scalar("rtx.native.capture.retainTextureData", FIELD(captureRetainTextureData), 0, 1));
        result.push_back(scalar("rtx.zUp", FIELD(zUp), 0, 1));
        result.push_back(scalar("rtx.enableReplacementAssets", FIELD(replacementAssets), 0, 1));
        result.push_back(scalar("rtx.native.vramStatistics", FIELD(vramStatistics), 0, 1));
        result.push_back(scalar("rtx.native.meshes.refreshInPlace", FIELD(refreshGeometry), 0, 1));
        result.push_back(scalar("rtx.native.hostPasses", FIELD(hostPasses), 0, 1));
        result.push_back(scalar("rtx.native.hostPassEdges", FIELD(hostPassEdges), 0, 1));
        result.push_back(scalar("rtx.native.scene.enabled", FIELD(sceneEnabled), 0, 1));
        result.push_back(scalar("rtx.native.scene.blendedCutouts", FIELD(blendedCutouts), 0, 1));
        result.push_back(scalar("rtx.native.scene.persistentStatic", FIELD(persistentStatic), 0, 1));
        result.push_back(scalar("rtx.native.scene.modTextureIdleSeconds", FIELD(modTextureIdleSeconds), 0, 86400));
        result.push_back(scalar("rtx.native.scene.rasterVisibilityCulling", FIELD(rasterVisibilityCulling), 0, 1));
        result.push_back(
            scalar("rtx.native.scene.persistentStaticValidation", FIELD(persistentStaticValidation), 0, 1));
        result.push_back(scalar("rtx.native.asyncPresent", FIELD(asyncPresent), 0, 1));
        result.push_back(scalar("rtx.native.hdr", FIELD(hdr), 0, 1));
        result.push_back(scalar("rtx.native.hdrPeakNits", FIELD(hdrPeakNits), 80, 10000));
        result.push_back(scalar("rtx.native.hdrPaperWhiteNits", FIELD(hdrPaperWhiteNits), 80, 1000));
        result.push_back(scalar("rtx.native.hdrUiNits", FIELD(hdrUiNits), 80, 1000));
        result.push_back(scalar("rtx.native.screenshot.hdrPng", FIELD(screenshotHdrPng), 0, 1));
        result.push_back(scalar("rtx.native.screenshot.jxr", FIELD(screenshotJxr), 0, 1));
        result.push_back(scalar("rtx.native.screenshot.exr", FIELD(screenshotExr), 0, 1));
        result.push_back(scalar("rtx.native.frameGeneration", FIELD(frameGeneration), 0, 1));
        result.push_back(
            choices("rtx.native.frameGenerationBackend", FIELD(frameGenerationBackend), {"auto", "dlss", "fsr31"}));
        result.push_back(scalar("rtx.native.frameGenerationFrames", FIELD(frameGenerationFrames), 1, 3));
        result.push_back(scalar("rtx.native.lowLatency", FIELD(lowLatency), 0, 1));
        result.push_back(scalar("rtx.native.gpuPassTimers", FIELD(gpuPassTimers), 0, 1));
        result.push_back(scalar("rtx.native.sky.enabled", FIELD(sky.enabled), 0, 1));
        result.push_back(choices("rtx.native.sky.gameSky", FIELD(sky.gameSky), {"hide", "under", "over"}));
        result.push_back(scalar("rtx.native.sky.radianceScale", FIELD(sky.radianceScale), 1e-6, 1e6));
        result.push_back(scalar("rtx.native.sky.rasterExposure", FIELD(sky.rasterExposure), .01, 100));
        result.push_back(scalar("rtx.native.sky.ignoreGameControl", FIELD(sky.ignoreGameControl), 0, 1));
        result.push_back(scalar("rtx.native.xr.enable", FIELD(xr.enable), 0, 1));
        result.push_back(scalar("rtx.native.xr.headLook", FIELD(xr.headLook), 0, 1));
        result.push_back(scalar("rtx.native.xr.unitsPerMeter", FIELD(xr.unitsPerMeter), .001, 100000));
        result.push_back(scalar("rtx.native.xr.parallaxMargin", FIELD(xr.parallaxMargin), 0, 1));
        result.push_back(scalar("rtx.native.xr.renderScale", FIELD(xr.renderScale), .25, 2));
        result.push_back(scalar("rtx.native.xr.resolution", FIELD(xr.resolution), 0, 4));
        result.push_back(scalar("rtx.native.xr.depthTolerance", FIELD(xr.depthTolerance), .001, .5));
        result.push_back(scalar("rtx.native.xr.mirror", FIELD(xr.mirror), 0, 2));
        result.push_back(scalar("rtx.native.xr.eyeTrace", FIELD(xr.eyeTrace), 0, 1));
        result.push_back(scalar("rtx.native.xr.forwardStereo", FIELD(xr.forwardStereo), 0, 1));
        result.push_back(scalar("rtx.native.particles.enabled", FIELD(particles.enabled), 0, 1));
        result.push_back(scalar("rtx.native.particles.budget", FIELD(particles.budget), 1024, 262144));
        result.push_back(scalar("rtx.native.particles.spawnBudget", FIELD(particles.spawnBudget), 64, 65536));
        result.push_back(scalar("rtx.native.particles.precipitation", FIELD(particles.precipitation), 0, 1));
        result.push_back(scalar("rtx.native.particles.rain", FIELD(particles.rain), 0, 1));
        result.push_back(scalar("rtx.native.particles.snow", FIELD(particles.snow), 0, 1));
        result.push_back(scalar("rtx.native.particles.shelter", FIELD(particles.shelter), 0, 1));
        result.push_back(scalar("rtx.native.particles.followWeather", FIELD(particles.followWeather), 0, 1));
        result.push_back(scalar("rtx.native.particles.intensity", FIELD(particles.intensity), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.enabled", FIELD(physics.flowEnabled), 0, 1));
        result.push_back(
            choices("rtx.native.physics.flow.quality", FIELD(physics.quality), {"low", "medium", "high", "custom"}));
        result.push_back(scalar("rtx.native.physics.flow.maxExplosions", FIELD(physics.maxExplosions), 1, 64));
        result.push_back(scalar("rtx.native.physics.flow.linger", FIELD(physics.linger), 0, 60));
        result.push_back(scalar("rtx.native.physics.flow.cellSize", FIELD(physics.cellSize), 0.02, 2));
        result.push_back(scalar("rtx.native.physics.flow.maxBlocks", FIELD(physics.maxBlocks), 64, 65536));
        result.push_back(scalar("rtx.native.physics.flow.stepsPerSecond", FIELD(physics.stepsPerSecond), 15, 240));
        result.push_back(scalar("rtx.native.physics.flow.calmStepsPerSecond", FIELD(physics.calmStepsPerSecond), 15, 240));
        result.push_back(scalar("rtx.native.physics.flow.calmDistance", FIELD(physics.calmDistance), 0, 1000));
        result.push_back(scalar("rtx.native.physics.flow.smokeFade", FIELD(physics.smokeFade), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.coolingRate", FIELD(physics.coolingRate), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.buoyancy", FIELD(physics.buoyancy), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.vorticity", FIELD(physics.vorticity), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.turbulence", FIELD(physics.turbulence), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.fuelDarkening", FIELD(physics.fuelDarkening), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.expansion", FIELD(physics.expansion), 0, 50));
        result.push_back(scalar("rtx.native.physics.flow.smokePerBurn", FIELD(physics.smokePerBurn), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.sourceScale", FIELD(physics.sourceScale), 0.05, 2));
        result.push_back(scalar("rtx.native.physics.flow.dustWeight", FIELD(physics.dustWeight), 0, 5));
        result.push_back(scalar("rtx.native.physics.flow.burnRate", FIELD(physics.burnRate), 0.05, 20));
        result.push_back(scalar("rtx.native.physics.flow.heatPerBurn", FIELD(physics.heatPerBurn), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.dustSpread", FIELD(physics.dustSpread), 0, 5));
        result.push_back(scalar("rtx.native.physics.flow.columnRise", FIELD(physics.columnRise), 0, 5));
        result.push_back(scalar("rtx.native.physics.flow.collision", FIELD(physics.collision), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.warmStart", FIELD(physics.warmStart), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.sharedMemory", FIELD(physics.sharedMemory), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.computeQueue", FIELD(physics.computeQueue), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.maxSources", FIELD(physics.maxSources), 1, 1024));
        result.push_back(scalar("rtx.native.physics.flow.spriteScale", FIELD(physics.spriteScale), 0.1, 3));
        result.push_back(scalar("rtx.native.physics.flow.spriteHeat", FIELD(physics.spriteHeat), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.spriteSmoke", FIELD(physics.spriteSmoke), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.smokeDensity", FIELD(physics.smokeDensity), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.smokeColor.r", FIELD(physics.smokeColor[0]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.smokeColor.g", FIELD(physics.smokeColor[1]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.smokeColor.b", FIELD(physics.smokeColor[2]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.marchSteps", FIELD(physics.marchSteps), 4, 256));
        result.push_back(scalar("rtx.native.physics.flow.temperatureMax", FIELD(physics.temperatureMax), 0.1, 20));
        result.push_back(scalar("rtx.native.physics.flow.ignition", FIELD(physics.ignition), 0, 5));
        result.push_back(scalar("rtx.native.physics.flow.kelvinMin", FIELD(physics.kelvinMin), 500, 10000));
        result.push_back(scalar("rtx.native.physics.flow.kelvinMax", FIELD(physics.kelvinMax), 500, 10000));
        result.push_back(scalar("rtx.native.physics.flow.emissionScale", FIELD(physics.emissionScale), 0, 10000));
        result.push_back(scalar("rtx.native.physics.flow.lightScale", FIELD(physics.lightScale), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.fire.enabled", FIELD(physics.fire.enabled), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.fire.cellSize", FIELD(physics.fire.cellSize), 0.01, 1));
        result.push_back(scalar("rtx.native.physics.flow.fire.maxBlocks", FIELD(physics.fire.maxBlocks), 64, 16384));
        result.push_back(scalar("rtx.native.physics.flow.fire.coolingRate", FIELD(physics.fire.coolingRate), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.fire.buoyancy", FIELD(physics.fire.buoyancy), 0, 40));
        result.push_back(scalar("rtx.native.physics.flow.fire.vorticity", FIELD(physics.fire.vorticity), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.fire.turbulence", FIELD(physics.fire.turbulence), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.fire.fuelDarkening", FIELD(physics.fire.fuelDarkening), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.fire.burnRate", FIELD(physics.fire.burnRate), 0.05, 20));
        result.push_back(scalar("rtx.native.physics.flow.fire.heatPerBurn", FIELD(physics.fire.heatPerBurn), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.fire.smokePerBurn", FIELD(physics.fire.smokePerBurn), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.fire.smokeFade", FIELD(physics.fire.smokeFade), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.fire.heat", FIELD(physics.fire.heat), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.fire.fuel", FIELD(physics.fire.fuel), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.fire.glow", FIELD(physics.fire.glow), 0, 4));
        result.push_back(scalar("rtx.native.physics.flow.fire.contrast", FIELD(physics.fire.contrast), 0.5, 4));
        result.push_back(scalar("rtx.native.physics.flow.fire.soot", FIELD(physics.fire.soot), 0, 60));
        result.push_back(scalar("rtx.native.physics.flow.fire.sourceScale", FIELD(physics.fire.sourceScale), 0.1, 3));
        result.push_back(scalar("rtx.native.physics.flow.fire.flicker", FIELD(physics.fire.flicker), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.vapour.enabled", FIELD(physics.vapour.enabled), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.vapour.cellSize", FIELD(physics.vapour.cellSize), 0.01, 1));
        result.push_back(scalar("rtx.native.physics.flow.vapour.maxBlocks", FIELD(physics.vapour.maxBlocks), 64, 16384));
        result.push_back(scalar("rtx.native.physics.flow.vapour.coolingRate", FIELD(physics.vapour.coolingRate), 0, 20));
        result.push_back(scalar("rtx.native.physics.flow.vapour.buoyancy", FIELD(physics.vapour.buoyancy), 0, 40));
        result.push_back(scalar("rtx.native.physics.flow.vapour.vorticity", FIELD(physics.vapour.vorticity), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.vapour.turbulence", FIELD(physics.vapour.turbulence), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.vapour.fade", FIELD(physics.vapour.fade), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.vapour.smoke", FIELD(physics.vapour.smoke), 0, 10));
        result.push_back(scalar("rtx.native.physics.flow.vapour.density", FIELD(physics.vapour.density), 0, 100));
        result.push_back(scalar("rtx.native.physics.flow.vapour.color.r", FIELD(physics.vapour.color[0]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.vapour.color.g", FIELD(physics.vapour.color[1]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.vapour.color.b", FIELD(physics.vapour.color[2]), 0, 1));
        result.push_back(scalar("rtx.native.physics.flow.push", FIELD(physics.push), 0, 4));
        result.push_back(scalar("rtx.native.physics.flow.waterSteam", FIELD(physics.waterSteam), 0, 1));
        result.push_back({"rtx.hideInstanceTextures",
            [](const Settings &s) {
              std::string text;
              for (size_t i = 0; i < s.hideTextures.size(); ++i) {
                if (i > 0)
                  text += ", ";
                char buf[32];
                snprintf(buf, sizeof(buf), "0x%llX", (unsigned long long)s.hideTextures[i]);
                text += buf;
              }
              return text;
            },
            [](Settings &s, std::string_view text) {
              s.hideTextures.clear();
              while (!text.empty()) {
                auto comma = text.find(',');
                auto item = trim(comma == text.npos ? text : text.substr(0, comma));
                if (comma == text.npos)
                  text = {};
                else
                  text = text.substr(comma + 1);
                if (item.empty())
                  continue;
                uint64_t hash = 0;
                if (item.size() > 2 && item[0] == '0' && (item[1] == 'x' || item[1] == 'X')) {
                  auto res = std::from_chars(item.data() + 2, item.data() + item.size(), hash, 16);
                  if (res.ec == std::errc{})
                    s.hideTextures.push_back(hash);
                } else {
                  auto res = std::from_chars(item.data(), item.data() + item.size(), hash, 10);
                  if (res.ec == std::errc{})
                    s.hideTextures.push_back(hash);
                }
              }
              return true;
            }});
#undef TRACE
#undef FIELD
        return result;
      }();
      return entries;
    }
  } // namespace

  bool isAtmosphereKey(std::string_view key) { return key.starts_with("rtx.atmosphere."); }

  bool known(std::string_view key) {
#if REMIX_HAS_NUMOS
    if (isAtmosphereKey(key))
      return numos::findSetting(key) != nullptr;
#endif
    return isAtmosphereKey(key) ||
           std::any_of(registry().begin(), registry().end(), [&](const Entry &entry) { return entry.key == key; });
  }

  SetResult set(Settings &settings, std::string_view key, std::string_view value) {
    for (const auto &entry : registry())
      if (entry.key == key)
        return entry.write(settings, value) ? SetResult::Success : SetResult::Invalid;
    if (isAtmosphereKey(key))
      return setAtmosphere(settings.sky.atmosphere, key, value);
    return SetResult::Unknown;
  }

  bool validate(const Settings &settings, std::string &error) {
    Settings checked;
    for (const auto &entry : registry()) {
      if (!entry.write(checked, entry.read(settings))) {
        error = "Invalid value for " + entry.key;
        return false;
      }
    }
    for (const auto &[key, value] : settings.sky.atmosphere) {
      if (setAtmosphere(checked.sky.atmosphere, key, value) != SetResult::Success) {
        error = "Invalid value for " + key;
        return false;
      }
    }
    if (settings.trace.sharcReset) {
      error = "Cache reset is an action, not a profile setting";
      return false;
    }
    return true;
  }

  std::string serialize(const Settings &settings, const UnknownSettings &unknown) {
    std::string text = "# OpenRemix configuration profile\nprofile.version = 1\n";
    for (const auto &entry : registry())
      text += entry.key + " = " + entry.read(settings) + "\n";
    for (const auto &[key, value] : settings.sky.atmosphere)
      text += key + " = " + value + "\n";
    if (!unknown.empty())
      text += "\n# Unrecognized settings retained for compatibility\n";
    for (const auto &[key, value] : unknown)
      text += key + " = " + value + "\n";
    return text;
  }

  bool parse(std::string_view text, Settings &settings, UnknownSettings &unknown, std::vector<std::string> &warnings,
             std::string &error) {
    if (text.starts_with("\xef\xbb\xbf"))
      text.remove_prefix(3);
    Settings next;
    UnknownSettings extra;
    std::vector<std::string> notices;
    std::set<std::string> seen;
    bool version = false;
    size_t line = 0;
    while (!text.empty()) {
      ++line;
      auto end = text.find('\n');
      auto item = trim(text.substr(0, end));
      text = end == text.npos ? std::string_view{} : text.substr(end + 1);
      if (item.empty() || item.front() == '#' || item.front() == ';')
        continue;
      const auto equal = item.find('=');
      const auto key = trim(item.substr(0, equal));
      if (equal == item.npos || key.empty() || !seen.emplace(key).second) {
        error = "Malformed or duplicate key at line " + std::to_string(line);
        return false;
      }
      const auto value = trim(item.substr(equal + 1));
      if (key == "profile.version") {
        if (value != "1") {
          error = "Unsupported profile version: " + std::string(value);
          return false;
        }
        version = true;
        continue;
      }
      const auto result = set(next, key, value);
      if (result == SetResult::Invalid) {
        error = "Invalid value for " + std::string(key);
        return false;
      }
      if (result == SetResult::Unknown) {
        // Never replay one-shot actions from a file.
        if (key == "rtx.native.pathtrace.sharcReset") {
          notices.push_back("Ignored one-shot action: " + std::string(key));
        } else {
          extra.emplace(key, value);
          notices.push_back("Unknown key retained: " + std::string(key));
        }
      }
    }
    if (!version) {
      error = "Missing profile.version";
      return false;
    }
    migrateAtmosphere(next, notices);
    if (!validate(next, error))
      return false;
    settings = next;
    unknown = std::move(extra);
    warnings = std::move(notices);
    return true;
  }
} // namespace remix::config
