// RemixFX without a graphics card: the check of a compiled shader against its
// header, the options' text and the camera values the shaders get. With a
// folder as its argument it also checks every effect in it, one line each.
#include "postfx/remixfx_frame.h"
#include "postfx/remixfx_module.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

using namespace remix;
using namespace remix::postfx;

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool near(float a, float b, float tolerance = 1e-3f) { return std::abs(a - b) <= tolerance; }

  RtxExternalEffectManifest parse(const std::string &text) {
    std::istringstream stream(text);
    RtxExternalEffectManifest manifest;
    std::string error;
    require(parseRtxExternalEffectManifest(stream, "test", manifest, error), error.c_str());
    return manifest;
  }

  // A compute module in the few instructions the reader looks at.
  struct Module {
    std::vector<uint32_t> code{0x07230203, 0x10500, 0, 1000, 0};
    uint32_t next = 100;
    void add(uint32_t op, std::vector<uint32_t> operands) {
      code.push_back(uint32_t(operands.size() + 1) << 16 | op);
      code.insert(code.end(), operands.begin(), operands.end());
    }
    Module(uint32_t model = 5, uint32_t x = 8, uint32_t y = 8) {
      add(17, {1});
      add(15, {model, 1, 0x6e69616d, 0});
      add(16, {1, 17, x, y, 1});
      add(19, {90}); // OpTypeVoid, any type an image may name
    }
    // `sampled` 1: a texture, 2: storage.
    void image(uint32_t binding, uint32_t sampled, bool combined = false, uint32_t set = 0) {
      const uint32_t variable = next++, type = next++, wrapped = next++, pointer = next++;
      add(71, {variable, 33, binding});
      add(71, {variable, 34, set});
      add(25, {type, 90, 1, 0, 0, 0, sampled, 0});
      if (combined)
        add(27, {wrapped, type});
      add(32, {pointer, 0, combined ? wrapped : type});
      add(59, {pointer, variable, 0});
    }
  };
  bool accepted(const RtxExternalEffectManifest &manifest, const Module &source, std::string &error,
                std::vector<RemixFxSlot> *out = nullptr, size_t pass = 0) {
    RemixFxModule module;
    std::vector<RemixFxSlot> slots;
    error.clear();
    const bool ok = reflectRemixFxModule(source.code, module, error) &&
                    checkRemixFxPass(manifest, manifest.passes[pass], module, slots, error);
    if (out)
      *out = slots;
    return ok;
  }

  void modules() {
    const auto single = parse("//! remixfx effect.name = One\n");
    std::string error;
    std::vector<RemixFxSlot> slots;
    Module good;
    good.image(0, 1, true);
    good.image(1, 2);
    good.image(2, 1);
    require(accepted(single, good, error, &slots) && slots.size() == 3 && slots[1].binding == 1 &&
                slots[1].type == RemixFxDescriptor::StorageImage,
            "A one-pass effect loads with the bindings its shader uses");
    Module silent;
    silent.image(0, 1, true);
    require(!accepted(single, silent, error) && error.find("never stores") != std::string::npos,
            "A pass that writes nothing is refused");
    Module foreign = good;
    foreign.image(25, 1);
    require(!accepted(single, foreign, error) && error.find("outside") != std::string::npos,
            "An unknown binding is refused");
    Module set = good;
    set.image(3, 1, false, 1);
    require(!accepted(single, set, error) && error.find("set 1") != std::string::npos, "Only set 0 is bound");
    Module wrong = good;
    wrong.image(5, 2);
    require(!accepted(single, wrong, error) && error.find("bound as a sampled image") != std::string::npos,
            "A binding of another kind is refused");
    Module undeclared = good;
    undeclared.image(32, 1);
    require(!accepted(single, undeclared, error) && error.find("does not declare 'read") != std::string::npos,
            "An undeclared texture is refused");
    require(!accepted(single, Module(4), error) && !accepted(single, Module(5, 0), error),
            "Only a compute shader with a workgroup size loads");
    Module cut = good;
    cut.code.pop_back();
    require(!accepted(single, cut, error) && error.find("damaged") != std::string::npos, "A cut off file is refused");
    cut.code.assign(3, 0);
    require(!accepted(single, cut, error), "A file that is no shader is refused");
    // Every shorter copy is read without leaving its bounds.
    for (size_t size = 0; size < good.code.size(); ++size) {
      Module part = good;
      part.code.resize(size);
      accepted(single, part, error);
    }

    const auto file =
        parse("//! remixfx texture.lut.file = lut.png\n//! remixfx pass.main = entry main read lut write output\n");
    Module lut = good;
    lut.image(32, 1, true);
    require(accepted(file, lut, error, &slots) && slots.back().type == RemixFxDescriptor::CombinedImageSampler,
            error.c_str());
    Module plain = good;
    plain.image(32, 1);
    require(!accepted(file, plain, error) && error.find("must be Sampler2D") != std::string::npos,
            "A file texture has to be a Sampler2D");
    require(!accepted(file, good, error) && error.find("REMIXFX_READ(REMIXFX_TEX_lut)") != std::string::npos,
            "A declared texture has to be used");

    require(remixFxFileId("b3_bloom.remixfx.slang") == "b3_bloom" && remixFxFileId("notes.slang").empty() &&
                remixFxShaderFileName("b3_bloom", "downMain") == "b3_bloom.remixfx.downMain.spv",
            "Compiled shaders are found beside the effect");
  }

  void options() {
    const auto manifest = parse("//! remixfx effect.id = glow\n"
                                "//! remixfx effect.enabled = false\n"
                                "//! remixfx param.amount = float 0.5 [0..1]\n"
                                "//! remixfx param.count = int 3 [1..8]\n"
                                "//! remixfx param.on = bool false\n"
                                "//! remixfx param.tint = color3 1 1 1 [0..1]\n");
    require(!remixFxEnabled(manifest, {}) && remixFxEnabled(manifest, parseRemixFxAssignments("a=0;glow=1")) &&
                !remixFxEnabled(manifest, parseRemixFxAssignments("glow=1;glow=0")),
            "The last entry of an effect decides");
    const auto values = [&](const char *text) {
      return remixFxParameterValues(manifest, parseRemixFxAssignments(text));
    };
    const auto defaults = values("");
    require(defaults.size() == 6 && defaults[0] == .5f && defaults[1] == 3 && defaults[2] == 0 && defaults[5] == 1,
            "Values start at the header's defaults");
    const auto set = values("glow/amount=4;glow/count=5.6;glow/on=0.7;glow/tint=0.1 0.2 0.3;other/amount=9");
    require(set[0] == 1 && set[1] == 6 && set[2] == 1 && near(set[4], .2f, 1e-6f), "Values stay in range and in type");
    const auto bad = values("glow/amount=nan;glow/tint=0.1 0.2;glow/count=x");
    require(bad == defaults, "Unreadable entries keep the default");
    require(mergeRemixFxAssignments("a=1;b=0", "b=1;c=0") == "a=1;b=1;c=0" && mergeRemixFxAssignments("", "") == "" &&
                mergeRemixFxAssignments("a=1", "nonsense;=2") == "a=1",
            "A change keeps the entries it does not name");
  }

  void camera(bool rightHanded) {
    // 90 degrees across and down on a square picture, near 0.1, far 100,
    // Vulkan's y down; the eye at (1, 2, 3).
    remixfx::Camera c;
    const float side = rightHanded ? -1.f : 1.f, n = .1f, f = 100;
    c.projection = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, side * f / (f - n), side, 0, 0, -n * f / (f - n), 0};
    c.view = scene::identity();
    c.view[12] = -1, c.view[13] = -2, c.view[14] = -3;
    c.previousView = c.view;
    c.previousProjection = c.projection;
    c.renderSize[0] = c.renderSize[1] = 100;
    c.jitter[0] = .25f, c.jitter[1] = -.5f;
    remixfx::FrameData d{};
    require(remixfx::fillCamera(d, c), "A camera converts");
    const auto apply = [](const scene::Matrix &m, const float (&p)[4], float (&out)[4]) {
      for (int row = 0; row < 4; ++row)
        out[row] = m[row] * p[0] + m[4 + row] * p[1] + m[8 + row] * p[2] + m[12 + row] * p[3];
    };
    // One to the right, one up, four ahead.
    const float point[4] = {2, 3, 3 + side * 4, 1};
    float v[4], h[4];
    apply(d.worldToView, point, v);
    require(near(v[0], 1) && near(v[1], 1) && near(v[2], 4), "View z grows forward");
    apply(d.viewToProjection, v, h);
    require(near(h[3], 4) && near(h[0] / h[3], .25f) && near(h[1] / h[3], .25f), "Projected y points up");
    require(near(d.nearPlane, n, 1e-4f) && d.cameraFlags == 0, "The near plane comes from the projection");
    // As remixFxReconstructViewPosition: a pixel's position and its depth
    // through the jittered inverse give back the point its ray hit.
    const float s = 50 * (1 + .25f), t = 50 * (1 - .25f);   // the point on the picture, y down
    const float px = s - c.jitter[0], py = t - c.jitter[1]; // the pixel position whose ray passes there
    const float ndc[4] = {px / 100 * 2 - 1, 1 - py / 100 * 2, 1, 1};
    float direction[4];
    apply(d.projectionToViewJittered, ndc, direction);
    const float scale = 4 / (direction[2] / direction[3]);
    require(near(direction[0] / direction[3] * scale, 1) && near(direction[1] / direction[3] * scale, 1),
            "The jittered inverse follows the traced ray");
    apply(d.worldToProjectionJittered, point, h);
    require(near(h[0] / h[3], ndc[0]) && near(h[1] / h[3], ndc[1]), "The jittered projection agrees with it");
    const float relative[4] = {1, 1, side * 4, 1};
    apply(d.translatedWorldToView, relative, v);
    require(near(v[0], 1) && near(v[2], 4), "Translated world space starts at the camera");
    c.projection.fill(0);
    require(!remixfx::fillCamera(d, c) && d.viewToWorld == scene::identity() && d.renderSize[0] == 100,
            "A broken camera becomes the identity");
  }

  int folder(const char *path) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    for (const auto &entry : fs::recursive_directory_iterator(path))
      if (entry.is_regular_file() && !remixFxFileId(entry.path().filename().string()).empty())
        files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    int failures = files.empty();
    for (const auto &file : files) {
      const auto id = remixFxFileId(file.filename().string());
      std::ifstream stream(file);
      RtxExternalEffectManifest manifest;
      std::string error, notes;
      bool ok = parseRtxExternalEffectManifest(stream, id, manifest, error);
      for (const auto &warning : manifest.warnings)
        notes += "\n    warning: " + warning;
      uint32_t shaders = 0;
      for (const auto &pass : manifest.passes) {
        if (!ok)
          break;
        const auto spirv = file.parent_path() / remixFxShaderFileName(id, pass.entryPoint);
        std::ifstream binary(spirv, std::ios::binary);
        if (!binary) {
          notes += "\n    not compiled: " + spirv.filename().string();
          continue;
        }
        const std::vector<char> bytes((std::istreambuf_iterator<char>(binary)), std::istreambuf_iterator<char>());
        std::vector<uint32_t> code(bytes.size() / 4);
        std::copy_n(bytes.data(), code.size() * 4, reinterpret_cast<char *>(code.data()));
        RemixFxModule module;
        std::vector<RemixFxSlot> slots;
        ok = reflectRemixFxModule(code, module, error) && checkRemixFxPass(manifest, pass, module, slots, error);
        if (!ok)
          error = pass.id + ": " + error;
        ++shaders;
      }
      for (const auto &texture : manifest.textures)
        if (!texture.file.empty() && !fs::exists(file.parent_path() / texture.file))
          notes += "\n    image not found: " + texture.file;
      std::printf("%s %s: %s, %zu passes (%u shaders checked), %zu textures, %zu settings%s%s\n", ok ? "ok  " : "FAIL",
                  id.c_str(), manifest.domain == RtxExternalEffectDomain::HDR ? "hdr" : "display",
                  manifest.passes.size(), shaders, manifest.textures.size(), manifest.parameters.size(),
                  ok ? "" : ("\n    " + error).c_str(), notes.c_str());
      failures += !ok;
    }
    return failures;
  }
} // namespace

int main(int argc, char **argv) {
  modules();
  options();
  camera(true);
  camera(false);
  if (argc > 1)
    return folder(argv[1]) ? 1 : 0;
  std::puts("RemixFX module, option and camera tests passed.");
  return 0;
}
