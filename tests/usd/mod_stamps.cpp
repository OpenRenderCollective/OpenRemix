// When a mod's files changed under its own load, which makes it load again.
#include "usd/mod_stamps.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace remix::usd;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
} // namespace

int main() {
  const std::filesystem::file_time_type began{std::chrono::hours(100)};
  const auto old = began - std::chrono::hours(1), late = began + std::chrono::seconds(1);
  const auto absent = std::filesystem::file_time_type::min();
  const Stamps before{{"mod.usda", {old, 10}}, {"track-a.usda", {old, 20}}, {"wood.dds", {absent, 0}}};
  require(!changedDuringLoad(before, before, began), "nothing changed");
  // The mod chose other layers: neither the new ones nor the missing old ones are a change.
  require(!changedDuringLoad(before, {{"mod.usda", {old, 10}}, {"track-b.usda", {old, 30}}}, began),
          "other layers are no change");
  require(!changedDuringLoad({}, before, began), "the first load");
  require(changedDuringLoad(before, {{"mod.usda", {late, 10}}}, began), "a known file written meanwhile");
  require(changedDuringLoad(before, {{"mod.usda", {old, 11}}}, began), "a known file of another size");
  require(changedDuringLoad(before, {{"wood.dds", {old, 5}}}, began), "a missing file that appeared, with an old time");
  require(changedDuringLoad(before, {{"track-b.usda", {late, 30}}}, began), "a new layer written meanwhile");
  // The load after it finds the same stamps, times in the future included: it settles.
  const Stamps ahead{{"track-b.usda", {late, 30}}};
  require(!changedDuringLoad(ahead, ahead, began), "a file from the future loads once more, not for ever");
  std::puts("mod stamps passed");
}
