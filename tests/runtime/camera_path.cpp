#include "api/camera_path.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

// A recorded camera path: the first view while it holds, then one a frame,
// every Nth kept, and the host's own camera again after the last.
namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
} // namespace

int main() {
  const auto file = std::filesystem::current_path() / "camera-path-test.txt";
  {
    std::ofstream out(file);
    for (int step = 0; step < 5; ++step) {
      for (int i = 0; i < 16; ++i)
        out << step * 100 + i << ' ';
      out << '\n';
    }
    out << "1 2 3\n"; // half a line: not a step
  }
  remix::api::CameraPath path;
  require(!path.begin("") && !path.begin("no-such-file 1 0") && !path.playing(), "A path without steps plays");
  require(!path.begin(file.string() + " 0 0"), "Every 0th frame was accepted");
  require(path.begin(file.string() + " 2 3") && path.playing(), "A path does not start");

  remixapi_CameraInfo host{}, out{};
  host.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
  host.type = REMIXAPI_CAMERA_TYPE_WORLD;
  reinterpret_cast<float *>(host.view)[0] = -1;
  const int expected[] = {0, 0, 0, 0, 1, 2, 3, 4}; // three frames at the first, then on
  const int kept[] = {-1, -1, -1, 0, -1, 2, -1, 4};
  for (int frame = 0; frame < 8; ++frame) {
    const auto *view = reinterpret_cast<const float *>(path.camera(&host, out)->view);
    require(view[0] == expected[frame] * 100.f && view[15] == expected[frame] * 100.f + 15, "Wrong step of the path");
    require(path.kept() == kept[frame], "Wrong frame kept");
    require(path.advance() == (frame < 7), "The path ends at the wrong frame");
  }
  require(path.camera(&host, out) == &host && path.kept() == -1, "The host's camera did not come back");
  require(path.begin(file.string() + " 1 0"), "A path does not start again");
  host.type = REMIXAPI_CAMERA_TYPE_SKY;
  require(path.camera(&host, out) == &host, "Another camera than the world's was replaced");
  std::filesystem::remove(file);
  std::puts("Recorded camera paths passed");
}
