// remix_raw_light_ext.h without a device: the calls before startup, and the
// depth conversions of runtime/raw_light_depth.h and the handle types of
// runtime/external_handle.h.
#include "runtime/external_handle.h"
#include "runtime/raw_light_depth.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool same(double a, double b) { return std::abs(a - b) <= 1e-5 * std::max(1., std::abs(b)); }

  // The library's depth is a + b / w; `expected` is what the host's own buffer holds.
  void depths() {
    using namespace remix::raw;
    DepthTarget target;
    const auto at = [&](double w) { return target.terms.a + target.terms.b / w; };
    remixapi_RawLightDepthEXT depth{REMIXAPI_RAW_LIGHT_DEPTH_PLANES_EXT, false, .1f, 100, {}};
    require(!depthTarget(depth, target) && same(at(.1), 0) && same(at(100), 1) && target.miss == 1, "Planes");
    require(same(at(5), 100 / 99.9 - 10 / 99.9 / 5), "Planes at 5");
    depth.reversed = true;
    require(!depthTarget(depth, target) && same(at(.1), 1) && same(at(100), 0) && target.miss == 0, "Reversed planes");
    depth.farPlane = 0;
    require(!depthTarget(depth, target) && same(at(.1), 1) && same(at(10), .01), "Reversed, infinite");
    depth.reversed = false;
    require(!depthTarget(depth, target) && same(at(.1), 0) && same(at(10), .99), "Infinite");
    depth.nearPlane = 0;
    require(depthTarget(depth, target), "Near plane 0");
    depth.nearPlane = 1;
    depth.farPlane = .5f;
    require(depthTarget(depth, target), "Far before near");
    depth.farPlane = NAN;
    require(depthTarget(depth, target), "Far plane finite");
    depth.type = 3;
    require(depthTarget(depth, target), "Unknown type");

    depth = {REMIXAPI_RAW_LIGHT_DEPTH_VIEW_DISTANCE_EXT, false, 0, 500, {}};
    require(!depthTarget(depth, target) && target.viewDistance && target.miss == 500, "View distance");
    depth.farPlane = 0;
    require(depthTarget(depth, target), "View distance without a far plane");

    // Direct3D's left-handed projection, near 0.1 and far 100, alone and
    // behind a view that turns by 90 degrees and moves.
    depth = {REMIXAPI_RAW_LIGHT_DEPTH_PROJECTION_EXT, false, 0, 0, {}};
    require(depthTarget(depth, target), "An empty projection");
    const float a = 100 / 99.9f, b = -10 / 99.9f;
    depth.projection[0][0] = 1;
    depth.projection[1][1] = 2;
    depth.projection[2][2] = a;
    depth.projection[2][3] = 1;
    depth.projection[3][2] = b;
    require(!depthTarget(depth, target) && same(at(.1), 0) && same(at(100), 1), "Projection");
    // View forward along world x, camera at x = 7: w = x - 7.
    float turned[4][4] = {};
    turned[0][2] = a;
    turned[0][3] = 1;
    turned[1][1] = 2;
    turned[2][0] = -1;
    turned[3][2] = -7 * a + b;
    turned[3][3] = -7;
    std::memcpy(depth.projection, turned, sizeof(turned));
    require(!depthTarget(depth, target) && same(at(.1), 0) && same(at(5), a + b / 5), "View-projection");
    // Orthographic: w is 1 everywhere.
    std::memset(depth.projection, 0, sizeof(depth.projection));
    depth.projection[0][0] = depth.projection[1][1] = depth.projection[2][2] = depth.projection[3][3] = 1;
    require(depthTarget(depth, target), "Orthographic projection");
  }

  void handles() {
    using remix::external::handleProblem;
    require(handleProblem(0).empty(), "Direct3D 11 handles");
    require(handleProblem(1).find("type 1 ") != std::string::npos && !handleProblem(0xffffffff).empty(),
            "Unknown handles are refused by name");
  }
} // namespace

int main(int argc, char **argv) {
  depths();
  handles();
  if (argc < 2) // what needs no library
    return 0;
  remixapi_Interface api = {};
  remixapi_HMODULE library = nullptr;
#if defined(_WIN32)
  std::wstring path(argv[1], argv[1] + std::strlen(argv[1]));
  require(remixapi_lib_loadRemixDllAndInitialize(path.c_str(), &api, &library) == REMIXAPI_ERROR_CODE_SUCCESS,
          "Load runtime");
  const auto symbol = [&](const char *name) { return reinterpret_cast<void *>(GetProcAddress(library, name)); };
#else
  require(remixapi_lib_loadRemixDllAndInitialize(argv[1], &api, &library) == REMIXAPI_ERROR_CODE_SUCCESS,
          "Load runtime");
  const auto symbol = [&](const char *name) { return dlsym(library, name); };
#endif
  const auto configure = reinterpret_cast<PFN_remixapi_ConfigureRawLightEXT>(symbol("remixapi_ConfigureRawLightEXT"));
  const auto setFrame = reinterpret_cast<PFN_remixapi_SetRawLightFrameEXT>(symbol("remixapi_SetRawLightFrameEXT"));
  const auto getStatus = reinterpret_cast<PFN_remixapi_GetRawLightStatusEXT>(symbol("remixapi_GetRawLightStatusEXT"));
  require(configure && setFrame && getStatus, "Raw light exports");

  constexpr auto invalid = REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, early = REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
  int handle = 0; // never opened: there is no device
  remixapi_RawLightOutputEXT output{};
  output.structSize = sizeof(output);
  output.width = 640;
  output.height = 360;
  output.colorTexture = output.fence = &handle;
  require(configure(&output) == early && configure(nullptr) == early, "Output before startup");
  const auto rejected = [&](auto &&change) {
    auto changed = output;
    change(changed);
    return configure(&changed) == invalid;
  };
  require(rejected([](auto &o) { o.structSize = 8; }), "Output struct size");
  require(rejected([](auto &o) { o.width = 0; }) && rejected([](auto &o) { o.height = 100000; }), "Output size");
  require(rejected([](auto &o) { o.colorTexture = nullptr; }) && rejected([](auto &o) { o.fence = nullptr; }),
          "Output handles");
  require(rejected([](auto &o) { o.colorScale = -1; }) && rejected([](auto &o) { o.colorScale = NAN; }),
          "Output scale");
  remixapi_RawLightFrameEXT frame{};
  require(setFrame(nullptr) == invalid && setFrame(&frame) == invalid, "Frame struct size");
  frame.structSize = sizeof(frame);
  frame.signalValue = 1;
  require(setFrame(&frame) == early, "Frame before startup");
  remixapi_RawLightStatusEXT status{};
  require(getStatus(nullptr) == invalid && getStatus(&status) == invalid, "Status struct size");
  status.structSize = sizeof(status);
  require(getStatus(&status) == early, "Status before startup");
  return 0;
}
