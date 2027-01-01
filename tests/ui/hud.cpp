// The performance overlay (ui/hud.h) without a window or a GPU: which lines are chosen and how that
// is saved, what it says of made-up frames, that what is not known reads "n/a", and pictures of it
// over a bright and a dark background for a person to judge. hud FOLDER
#include "ui/hud.h"
#include "ui/profiles.h"
#include "software_draw.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "image/stb_image_write.h"

using namespace remix;
using namespace remix::ui;
namespace fs = std::filesystem;

namespace {
  int failures = 0;
  void check(bool condition, const std::string &message) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", message.c_str());
      ++failures;
    }
  }

  void choices() {
    check(hudItems().size() == size_t(HudItem::Count), "every line has a name");
    for (size_t i = 0; i < hudItems().size(); ++i)
      check(hudItemsFrom(hudItems()[i].id) == HudItems(1) << i, std::string(hudItems()[i].id) + " names its own line");
    std::string unknown;
    check(hudItemsFrom("FPS, gpu;devinfo gpuload,waffles", &unknown) ==
              (hudBit(HudItem::Fps) | hudBit(HudItem::Gpu) | hudBit(HudItem::Device)),
          "capitals, separators and DXVK's names");
    check(unknown == "waffles", "names there are none of are reported: " + unknown);
    check(hudItemsFrom("full") == hudAll && hudItemsFrom("1") == hudStandard() && !hudItemsFrom("none") &&
              !hudItemsFrom("0") && !hudItemsFrom(""),
          "full, 1, none, 0 and nothing");
    for (HudItems items : {HudItems(0), hudAll, hudStandard(), hudBit(HudItem::Passes) | hudBit(HudItem::Device)})
      check(hudItemsFrom(hudText(items)) == items, "written and read again: " + hudText(items));

    config::PanelState panel;
    check(!hudChoice(panel, "").shown, "off by itself");
    check(hudChoice(panel, "fps").shown && hudChoice(panel, "fps").items == hudBit(HudItem::Fps),
          "the setting's lines");
    check(!hudChoice(panel, "none").shown, "a setting of none leaves it off");
    panel.hud = config::HudShown::On;
    check(hudChoice(panel, "").items == hudStandard(), "turned on: the standard lines");
    panel.hudItems = "gpu,cpu";
    check(hudChoice(panel, "fps").items == (hudBit(HudItem::Gpu) | hudBit(HudItem::Cpu)), "the player's lines first");
    panel.hud = config::HudShown::Off;
    check(!hudChoice(panel, "full").shown, "turned off by the player, whatever the setting asks for");
  }

  void saving(const fs::path &folder) {
    config::Profiles profiles;
    profiles.startup(folder);
    config::PanelState panel;
    panel.hud = config::HudShown::On;
    panel.hudItems = "fps,passes";
    panel.hudSize = 1.5f;
    panel.hudCorner = 3;
    panel.hudKey = REMIXAPI_KEY_J;
    panel.hudModifiers = 6;
    profiles.savePanel(panel);
    config::Profiles again;
    again.startup(folder);
    check(again.panel() == panel, "the overlay's choices are kept");
    std::ofstream(folder / "state.conf") << "panel.side = left\npanel.hudSize = 900\npanel.hudCorner = middle\n"
                                            "panel.hudModifiers = 77\npanel.hudKey = 99999\npanel.hud = perhaps\n";
    config::Profiles odd;
    odd.startup(folder);
    config::PanelState expected;
    expected.hudSize = 3;
    check(odd.panel().hud == expected.hud && odd.panel().hudSize == 3 && odd.panel().hudCorner == 0 &&
              odd.panel().hudKey == expected.hudKey && odd.panel().hudModifiers == expected.hudModifiers,
          "values out of range are not taken");
    config::Settings settings;
    check(config::set(settings, "rtx.native.hud", "fps,limit") == config::SetResult::Success &&
              settings.hud == "fps,limit",
          "rtx.native.hud is a setting");
    check(config::set(settings, "rtx.native.hud", std::string(300, 'x')) == config::SetResult::Invalid,
          "but not of any length");
  }

  float luminance(ImVec4 c) {
    const auto linear = [](float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); };
    return .2126f * linear(c.x) + .7152f * linear(c.y) + .0722f * linear(c.z);
  }
  // Every color, on the shade over a white, a grey and a black picture.
  void contrasts() {
    const auto color = [](ImU32 value) { return ImGui::ColorConvertU32ToFloat4(value); };
    const float through = 1 - color(Hud::colors.shade).w;
    for (const float picture : {1.f, .5f, 0.f})
      for (const ImU32 text :
           {Hud::colors.label, Hud::colors.normal, Hud::colors.dim, Hud::colors.warning, Hud::colors.bad}) {
        const float behind = luminance(ImVec4(picture * through, picture * through, picture * through, 1));
        check((luminance(color(text)) + .05f) / (behind + .05f) >= 3.4f, "a color of the overlay is hard to read");
      }
  }

  const Hud::Line *find(const Hud &hud, std::string_view label) {
    for (const auto &line : hud.lines())
      if (line.label == label)
        return &line;
    return nullptr;
  }
  void says(const Hud &hud, std::string_view label, std::string_view text) {
    const auto *line = find(hud, label);
    check(line && line->text == text,
          std::string(label) + ": \"" + (line ? line->text : "no such line") + "\", not \"" + std::string(text) + "\"");
  }

  constexpr int64_t begin = 5'000'000'000;
  // Four seconds of frames: 12.5 ms each, every fiftieth 50 ms.
  int64_t play(Hud &hud, FrameTimes &times, const HudValues &values, HudItems items, bool generated) {
    int64_t now = begin;
    for (int i = 1; i <= 300; ++i) {
      if (generated)
        times.picture(FrameTimes::Generated, now);
      times.picture(FrameTimes::Rendered, now);
      if (hud.due(now, items))
        hud.update(values, items, now, times);
      now += int64_t((i % 50 ? 12.5 + .8 * std::sin(i * .7) : 50) * 1e6);
    }
    return now;
  }

  // Frames every 12.5 ms: 6 in the game, 3 recorded, `card` on the card, which starts `overlap` before
  // the frame ahead is done.
  latency::Summary frames(double card, double overlap, bool gpu = true) {
    latency::Recorder recorder;
    recorder.expectGpu(gpu);
    const auto at = [](double ms) { return begin + int64_t(ms * 1e6); };
    for (int i = 1; i <= 40; ++i) {
      const double start = i * 12.5;
      const auto mark = [&](latency::Point point, double ms) { recorder.mark(uint64_t(i), point, at(start + ms)); };
      mark(latency::FrameStart, 0);
      mark(latency::PresentCall, 6);
      mark(latency::SubmitStart, i % 2 ? 6.5 : 9);
      mark(latency::SubmitEnd, i % 2 ? 9.5 : 12);
      mark(latency::PresentStart, 12);
      mark(latency::PresentEnd, 12.2);
      if (gpu) {
        mark(latency::GpuStart, 20 - overlap);
        mark(latency::GpuEnd, 20 + card);
      }
    }
    return recorder.summary();
  }

  void costs() {
    const auto near = [](double a, double b) { return std::abs(a - b) < .01; };
    auto c = hudCosts(frames(5, 0), false);
    check(c && near(c->game, 6) && near(c->openremix, 3.5), "the processor's times, without the waiting");
    check(c && c->gpu && near(c->card, 5) && near(c->cardShare, .4), "the card's time and its share");
    check(c && c->limit == "the processor: the game's own frame", "the longest part limits");
    c = hudCosts(frames(12.5, 6), false);
    check(c && near(c->card, 12.5) && near(c->cardShare, 1), "overlapping frames count once");
    check(c && c->limit == "the graphics card", "the card limits");
    c = hudCosts(frames(12.5, 6), true);
    check(c && c->limit == "the graphics card, or the screen (V-Sync)", "with V-Sync it may be the screen");
    c = hudCosts(frames(0, 0, false), false);
    check(c && !c->gpu && c->limit.empty() && near(c->game, 6), "no card times: no limit named");
    check(!hudCosts({}, false), "no frames: nothing");
  }

  gpu::FrameTimings passes() {
    gpu::FrameTimings out;
    out.available = true;
    const char *names[] = {"Primary rays",
                           "Direct light",
                           "Indirect light",
                           "Denoiser: diffuse",
                           "Denoiser: specular",
                           "DLSS",
                           "Volumetrics",
                           "Tonemap",
                           "Sky",
                           "Bloom",
                           "Particles",
                           "Developer UI"};
    double time = 3.4;
    for (const char *name : names) {
      gpu::PassTiming pass;
      std::snprintf(pass.name, sizeof(pass.name), "%s", name);
      pass.milliseconds = pass.selfMilliseconds = time *= .75;
      out.passes.push_back(pass);
    }
    return out;
  }
  HudValues sample(const gpu::FrameTimings &timings, const latency::Summary &latency) {
    HudValues v;
    v.api = "Vulkan 1.4.312", v.device = "Example Graphics 9000 XT", v.driver = "exampledriver 26.12.1";
    v.renderWidth = 1707, v.renderHeight = 960, v.outputWidth = 2560, v.outputHeight = 1440;
    v.upscaler = "DLSS", v.renderer = "ray traced";
    v.memoryUsed = 7'650ll << 20, v.memoryAllowed = 14'900ll << 20;
    v.meshes = 4210, v.objects = 12804, v.surfaces = 15377, v.lights = 1204, v.activeLights = 512;
    v.textures = 3412;
    v.shaders = true, v.shadersDone = 120, v.shadersAsked = 412;
    v.latency = &latency;
    v.passes = &timings;
    return v;
  }

  void figures() {
    const auto timings = passes();
    const auto latency = frames(11.9, 0);
    auto values = sample(timings, latency);
    auto times = std::make_unique<FrameTimes>();
    Hud hud;
    times->picture(FrameTimes::Rendered, begin);
    check(times->pictures(FrameTimes::Rendered) == 0, "nothing is kept while it is off");
    times->want(true);
    const int64_t now = play(hud, *times, values, hudAll, true);
    hud.update(values, hudAll, now, *times);
    says(hud, "Driver", "exampledriver 26.12.1, Vulkan 1.4.312");
    says(hud, "Picture", "1707x960, shown at 2560x1440, DLSS, ray traced");
    says(hud, "Card memory", "7.47 of 14.55 GiB");
    says(hud, "Scene", "4,210 meshes, 12,804 objects, 15,377 surfaces");
    says(hud, "Lights", "1,204 in the scene, 512 in use");
    says(hud, "Textures", "3,412 loaded");
    says(hud, "Shaders", "compiling, 120 of 412 done");
    says(hud, "Card time", "11.9 ms a frame, busy 95% of the time");
    says(hud, "Processor", "game 6.0 ms, OpenRemix 3.5 ms");
    says(hud, "Limited by", "the graphics card");
    const auto *rate = find(hud, "Frame rate"), *time = find(hud, "Frame time");
    check(rate && rate->text.find("shown with the generated pictures") != std::string::npos,
          "generated pictures count apart");
    check(time && time->text.find("99% under 50.0") != std::string::npos,
          "the slow frames are in the slowest hundredth: " + (time ? time->text : std::string()));
    int listed = 0;
    for (const auto &line : hud.lines())
      listed += line.text.find(" ms\t") != std::string::npos;
    check(listed == 10, "ten passes");
    check(!hud.due(now + 1, hudAll) && hud.due(now + 1, hudStandard()) && hud.due(now + Hud::textInterval, hudAll),
          "made anew a few times a second, or for other lines");
    // The costs and the memory stay for a second.
    hud.reset();
    hud.update(values, hudAll, begin, *times);
    values.memoryUsed = 15'000ll << 20, values.latency = nullptr;
    hud.update(values, hudAll, begin + Hud::textInterval, *times);
    says(hud, "Card memory", "7.47 of 14.55 GiB");
    says(hud, "Limited by", "the graphics card");
    hud.update(values, hudAll, begin + Hud::costInterval, *times);
    check(find(hud, "Card memory")->tone == Hud::Tone::Bad, "more memory than allowed stands out");
    values.draws = 900;
    hud.update(values, hudAll, begin + 2 * Hud::costInterval, *times);
    says(hud, "Scene", "4,210 meshes, 900 draws");
    times->want(false);
    times->want(true);
    float newest[4];
    check(!times->intervals(newest, 4) && !times->pictures(FrameTimes::Generated), "turned on again: starts anew");
  }

  void unknownFigures() {
    auto times = std::make_unique<FrameTimes>();
    Hud hud;
    times->want(true);
    hud.update({}, hudAll, begin, *times);
    for (const auto &line : hud.lines())
      check(line.graph || line.text.find("n/a") != std::string::npos,
            line.label + " is not known, but says: " + line.text);
    // Few frames: an average, but no slowest hundredth.
    for (int i = 0; i <= 30; ++i)
      times->picture(FrameTimes::Rendered, begin + i * 10'000'000);
    hud.update({}, hudAll, begin + Hud::costInterval, *times);
    says(hud, "Frame rate", "100.0 fps");
    says(hud, "Frame time", "10.0 ms, 95% under 10.0, 99% under n/a");
    says(hud, "Card time", "n/a");
    // More pictures than are kept.
    for (int i = 31; i < 3000; ++i)
      times->picture(FrameTimes::Rendered, begin + i * 10'000'000ll);
    std::array<float, FrameTimes::capacity> newest;
    check(times->intervals(newest.data(), newest.size()) == newest.size() && std::abs(newest[0] - 10) < .01f,
          "the newest are kept");
  }

  bool save(const software::Picture &picture, const fs::path &path) {
    std::ofstream file(path, std::ios::binary);
    stbi_write_png_to_func(
        [](void *out, void *data, int size) {
          static_cast<std::ofstream *>(out)->write(static_cast<const char *>(data), size);
        },
        &file, picture.width, picture.height, 3, picture.rgb.data(), picture.width * 3);
    return bool(file);
  }

  // Twice in one picture: left over the bright sky, right over the dark.
  void picture(const fs::path &file, HudItems items, bool data, float size = 1) {
    ImGui::CreateContext();
    software::begin();
    toolkitStyle();
    toolkitFont();
    const float scale = 1.5f;
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetStyle().FontScaleDpi = scale;
    software::Picture out(2560, 1440);
    software::scenery(out);
    const auto before = out.rgb;
    auto &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(out.width), float(out.height));
    config::PanelState panel;
    panel.hudSize = size;
    const auto timings = passes();
    const auto latency = frames(11.9, 0);
    const HudValues values = data ? sample(timings, latency) : HudValues{};
    auto times = std::make_unique<FrameTimes>();
    times->want(true);
    Hud huds[2];
    int64_t now = begin;
    if (data) {
      now = play(huds[0], *times, values, items, false);
      play(huds[1], *times, values, items, false);
    }
    for (int i = 0; i < 3; ++i) {
      software::textures();
      io.DeltaTime = 1.f / 60;
      ImGui::NewFrame();
      for (uint32_t corner : {0u, 1u}) {
        panel.hudCorner = corner;
        huds[corner].update(values, items, now, *times);
        const auto space =
            huds[corner].draw(ImGui::GetBackgroundDrawList(), panel, io.DisplaySize, scale, 0, 0, *times);
        check((space.top > 0) == (corner == 0) && space.bottom == 0, "notices move only from the corner it is in");
      }
      check(!io.WantCaptureMouse && !io.WantCaptureKeyboard, "it takes no input");
      ImGui::Render();
    }
    software::draw(out);
    ImGui::DestroyContext();
    size_t changed = 0;
    for (size_t i = 0; i < before.size(); i += 3)
      changed += std::memcmp(&before[i], &out.rgb[i], 3) != 0;
    check(changed > 5000 && save(out, file), file.string() + ": not drawn");
  }
} // namespace

int main(int argc, char **argv) {
  if (argc < 2)
    return 2;
  const fs::path folder = argv[1], state = folder / "state";
  fs::create_directories(state);
  choices();
  costs();
  saving(state);
  figures();
  unknownFigures();
  contrasts();
  picture(folder / "overlay-default.png", hudStandard(), true);
  picture(folder / "overlay-full.png", hudAll, true);
  picture(folder / "overlay-full-large.png", hudAll, true, 1.25f);
  picture(folder / "overlay-nothing-known.png", hudAll, false);
  std::error_code ignored;
  fs::remove_all(state, ignored);
  std::printf("%d failures\n", failures);
  return failures != 0;
}
