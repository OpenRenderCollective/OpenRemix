#include "platform/gpu_markers.h"
#include <cstdio>
#include <cstdlib>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
} // namespace

int main() {
  using remix::gpu::positionText;
  const std::vector<std::string> passes = {"TLAS builds", "SHARC update (trace)", "SHARC resolve (entries)", "TAA"};
  require(positionText(passes, 0, 0).find("not begun a pass") != std::string::npos, "Not begun");
  require(positionText(passes, 2, 1) ==
              "last pass finished: \"TLAS builds\", last pass started: \"SHARC update (trace)\" (2 of 4)",
          "In one pass");
  require(
      positionText(passes, 4, 1).ends_with("started in between: \"SHARC update (trace)\", \"SHARC resolve (entries)\""),
      "The front end ran ahead of the pass that hangs");
  require(positionText(passes, 1, 0).starts_with("last pass finished: none"), "In the first pass");
  require(positionText(passes, 9, 9).find("none") != std::string::npos, "A number the frame does not have");
}
