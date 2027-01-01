#include "runtime/settings.h"
#include "runtime/sky_quality.h"
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }

  using namespace remix::config;
  std::string value(const numos::Settings &settings, std::string_view key) {
    const auto *info = numos::findSetting(key);
    require(info, "a default names a NUMOS setting");
    return numos::formatSetting(settings, *info);
  }
  bool same(const numos::Settings &a, const numos::Settings &b) {
    for (const auto &info : numos::settingInfos())
      if (numos::formatSetting(a, info) != numos::formatSetting(b, info))
        return false;
    return true;
  }

  // The v3 haze's defaults: for that haze alone, and never over a set value.
  void hazeDefaultsTest() {
    const std::string mode = "rtx.atmosphere.hazeMode", size = "rtx.atmosphere.aerialPerspectiveFroxelSizePixels",
                      map = "rtx.atmosphere.hazeSunShadowMap";
    const numos::Settings plain;
    require(same(skyValues({}), plain) && same(skyValues({{mode, "0"}}), plain), "the older haze keeps its settings");
    auto reference = plain;
    reference.hazeMode = 2;
    require(same(skyValues({{mode, "2"}}), reference), "the reference takes no speed setting");
    const auto v3 = skyValues({{mode, "1"}});
    auto expected = plain;
    expected.hazeMode = 1;
    for (const auto &entry : hazeDefaults) {
      require(value(v3, entry.key) == entry.value, "a default is in force, in NUMOS's format");
      require(value(plain, entry.key) != entry.value, "a default differs from NUMOS's");
      numos::setSetting(expected, entry.key, entry.value);
    }
    require(same(v3, expected), "the v3 haze changes nothing else");
    // A set value wins, NUMOS's own default too.
    const AtmosphereValues own{{mode, "1"}, {size, "8"}, {map, "0"}};
    require(value(skyValues(own), size) == "8" && value(skyValues(own), map) == "0", "a set value wins");
    // The older haze drawn in v3's place has its own grid, and the set values.
    auto standIn = skyValues({{mode, "1"}, {map, "1"}});
    standIn.hazeMode = 0;
    dropHazeDefaults({{mode, "1"}, {map, "1"}}, standIn);
    expected = plain;
    expected.hazeSunShadowMap = 1;
    require(same(standIn, expected), "the stand-in takes no v3 default");
    // Set through the host's call, and reset.
    Settings host;
    require(set(host, mode, "1") == SetResult::Success && set(host, size, "10") == SetResult::Success, "host sets");
    require(value(skyValues(host.sky.atmosphere), size) == "10", "the host's value wins");
    host.sky.atmosphere.erase(size);
    require(value(skyValues(host.sky.atmosphere), size) == "6", "the default holds again");
  }

  // A seed's configuration holds, whatever its haze starts with here.
  void seedTest() {
    const AtmosphereValues quality{{"rtx.atmosphere.qualityLevel", "1"}};
    for (const char *haze : {"0", "1", "2"})
      for (const bool own : {false, true}) {
        AtmosphereValues source{{"rtx.atmosphere.hazeMode", haze}, {"rtx.atmosphere.sunSize", "1.25"}};
        if (own)
          for (const auto &entry : hazeDefaults)
            switchSkyGroup(source, {&entry, 1}, false);
        auto set = quality;
        set["rtx.atmosphere.sunIntensity"] = "3";
        replaceSkyValues(set, skyValues(source));
        source.insert(*quality.begin());
        require(same(skyValues(set), skyValues(source)), "a seed's settings are in force");
      }
  }

  // The Sky tab's quality choice and speed boxes agree with the defaults.
  void skyTabTest() {
    const std::string mode = "rtx.atmosphere.hazeMode", size = "rtx.atmosphere.aerialPerspectiveFroxelSizePixels";
    require(skyQualityOf(skyValues({})) == 2 && skyQualityOf(skyValues({{mode, "1"}})) == 2, "the defaults are High");
    for (const char *haze : {"0", "1", "2"})
      for (int row = 0; row < int(std::size(skyQualities)); ++row) {
        AtmosphereValues set{{mode, haze}};
        applySkyQuality(set, row);
        require(skyQualityOf(skyValues(set)) == row, "a quality shows as chosen");
        setHazeMode(set, 1);
        require(skyQualityOf(skyValues(set)) == row, "it stays chosen with the v3 haze");
        require(row < 2 || !set.contains(size), "High and Ultra keep the v3 haze's grid");
        applySkyQuality(set, 2);
        require(set == AtmosphereValues{{mode, "1"}}, "High leaves nothing set");
      }
    AtmosphereValues custom{{size, "5"}};
    setHazeMode(custom, 1);
    require(custom.at(size) == "5", "another haze leaves a custom grid");

    const AtmosphereValues v3{{mode, "1"}};
    auto set = v3;
    require(skyGroupOn(skyValues(set), hazeTables) && skyGroupOn(skyValues(set), hazeCoarseShadows) &&
                !skyGroupOn(skyValues(set), hazeMoreShortcuts),
            "the boxes show the defaults");
    for (const auto &entry : hazeMoreShortcuts)
      require(value(skyValues(set), entry.key) != entry.value, "an untested shortcut is off");
    switchSkyGroup(set, hazeCoarseShadows, false);
    require(!skyGroupOn(skyValues(set), hazeCoarseShadows) && value(skyValues(set), hazeCoarseShadows[0].key) == "0",
            "a box turns its defaults off");
    require(skyGroupOn(skyValues(set), hazeTables), "and no others");
    switchSkyGroup(set, hazeCoarseShadows, true);
    require(set == v3, "ticked again, nothing stays set");
    switchSkyGroup(set, hazeMoreShortcuts, true);
    require(skyGroupOn(skyValues(set), hazeMoreShortcuts), "the other shortcuts turn on");
    switchSkyGroup(set, hazeMoreShortcuts, false);
    require(set == v3, "and off");
  }
} // namespace

int main() {
  hazeDefaultsTest();
  seedTest();
  skyTabTest();
  Settings settings;
  require(!settings.sky.enabled && settings.sky.gameSky == SkySettings::GameSky::Hide, "sky defaults");
  require(set(settings, "rtx.native.sky.enabled", "1") == SetResult::Success, "enable sky");
  require(set(settings, "rtx.native.sky.gameSky", "under") == SetResult::Success, "game sky mode");
  require(set(settings, "rtx.native.sky.gameSky", "sideways") == SetResult::Invalid, "invalid game sky mode");
  // NUMOS settings are validated and stored in NUMOS's own format.
  require(set(settings, "rtx.atmosphere.sunSize", " 1.25 ") == SetResult::Success, "NUMOS float");
  require(settings.sky.atmosphere.at("rtx.atmosphere.sunSize") == "1.25", "NUMOS value normalised");
  require(set(settings, "rtx.atmosphere.cloudEnabled", "False") == SetResult::Success, "NUMOS bool");
  require(settings.sky.atmosphere.at("rtx.atmosphere.cloudEnabled") == "False", "NUMOS bool normalised");
  require(set(settings, "rtx.atmosphere.sunSize", "warm") == SetResult::Invalid, "invalid NUMOS value");
  require(set(settings, "rtx.atmosphere.noSuchSetting", "1") == SetResult::Unknown, "unknown NUMOS key");
  require(isAtmosphereKey("rtx.atmosphere.sunSize") && !isAtmosphereKey("rtx.native.sky.enabled"), "key prefix");

  // The profile round-trips.
  Settings loaded;
  UnknownSettings unknown;
  std::vector<std::string> warnings;
  std::string error;
  require(parse(serialize(settings), loaded, unknown, warnings, error), error.c_str());
  require(loaded == settings, "sky settings round trip");

  // Deprecated NUMOS keys migrate once, on load, and are not written back.
  const char *legacy = "profile.version = 1\nrtx.atmosphere.cloudQuarterMarch = False\n";
  require(parse(legacy, loaded, unknown, warnings, error), error.c_str());
  require(!loaded.sky.atmosphere.contains("rtx.atmosphere.cloudQuarterMarch"), "deprecated key dropped");
  require(loaded.sky.atmosphere.at("rtx.atmosphere.cloudMarchRate") == "1", "deprecated key migrated");
  require(!warnings.empty(), "migration reported");
  require(serialize(loaded).find("cloudQuarterMarch") == std::string::npos, "deprecated key not saved");
  return 0;
}
