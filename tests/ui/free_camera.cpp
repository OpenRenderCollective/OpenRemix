// The free camera's behaviour (ui/free_camera.h) without a window or a GPU:
// where it starts, what the keys and the mouse do, who gets the input, saved
// positions and paths; and its window, drawn with every tab.
#include "ui/free_camera.h"
#include "ui/free_camera_input.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <imgui_internal.h>

using namespace remix;
using namespace remix::scene::free_camera;
namespace vk = config::vk;

static void require(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

namespace {
  constexpr double frame = 1 / 64.;

  // A game camera without rotation, looking along +z with y up (left-handed).
  Matrix4d gameCamera(double x, double y, double z) {
    Matrix4d m;
    for (int i = 0; i < 4; ++i)
      m[i][i] = 1;
    m[3][0] = x, m[3][1] = y, m[3][2] = z;
    return m;
  }

  struct Fixture {
    config::Settings settings;
    ui::FreeCamera camera{settings};
    Matrix4d game = gameCamera(10, 20, 30);
    ui::FreeCamera::Input input;
    scene::FreeCameraView view;

    Fixture() {
      settings.freeCamera.movementSmoothing = 0;
      settings.trace.sceneScale = .01f; // a unit is a centimetre
    }
    void step(int frames = 1) {
      for (int i = 0; i < frames; ++i) {
        camera.readInput(input);
        input.pressed = {};
        input.mouseRight = input.mouseDown = input.wheel = 0;
        view = camera.update(game, true, 1., frame, true);
      }
    }
    void press(const config::KeyCombination &keys) {
      for (const auto key : keys)
        input.held[key] = input.pressed[key] = true;
      step();
      release(keys);
    }
    void hold(const config::KeyCombination &keys) {
      for (const auto key : keys)
        input.held[key] = input.pressed[key] = true;
    }
    void release(const config::KeyCombination &keys) {
      for (const auto key : keys)
        input.held[key] = false;
    }
    bool isAt(double x, double y, double z, double tolerance = 1e-3) const {
      return std::abs(view.viewToWorld[3][0] - x) < tolerance && std::abs(view.viewToWorld[3][1] - y) < tolerance &&
             std::abs(view.viewToWorld[3][2] - z) < tolerance;
    }
  };

  void startAndMove() {
    Fixture f;
    f.step();
    require(!f.view.active && !f.camera.holdsMouse() && !f.camera.holdsGameInput(), "Off, the game has everything");
    f.settings.freeCamera.enabled = true;
    f.step();
    require(f.view.active && !f.view.cut && f.isAt(10, 20, 30), "It starts where the game's camera is, without a cut");
    f.game = gameCamera(500, 0, 0);
    f.step();
    require(f.isAt(10, 20, 30), "It does not follow the game's camera");
    require(f.camera.holdsMouse() && f.camera.holdsGameInput(), "Flying holds the mouse and the game's input");

    f.hold({'W'});
    f.step(64);
    require(f.isAt(10, 20, 230), "Forward: 200 cm in a second");
    f.hold({vk::LShift});
    f.step(64);
    require(f.isAt(10, 20, 1030), "Faster: four times");
    f.release({vk::LShift});
    f.hold({'C'});
    f.step(64);
    require(f.isAt(10, 20, 1080), "Slower: a quarter");
    f.release({'C'});
    f.settings.trace.sceneScale = 1; // a unit is a metre
    f.step(64);
    require(f.isAt(10, 20, 1082), "The speed is in the world's scale");
    f.settings.trace.sceneScale = .01f;
    f.release({'W'});

    f.input.wheel = 1;
    f.step();
    f.hold({'D'});
    f.step(64);
    require(f.isAt(250, 20, 1082), "The wheel changes the speed by 1.2 a notch");
    f.input.held[vk::Control] = true;
    f.step(4);
    require(f.isAt(250, 20, 1082), "Combinations with Ctrl are not the camera's");
    f.input.held[vk::Control] = false;
    f.input.wantsText = true;
    f.step(4);
    require(f.isAt(250, 20, 1082), "Typing does not move it");
    f.input.wantsText = false;
    f.input.inForeground = false;
    f.step(4);
    require(f.isAt(250, 20, 1082) && !f.camera.holdsMouse(), "Another program in front: nothing moves");
    f.input.inForeground = true;
    f.release({'D'});

    f.press({vk::Home});
    require(f.view.cut && f.isAt(500, 0, 0), "Home jumps to the game's camera, with a cut");
    f.settings.freeCamera.followGameCamera = true;
    f.game = gameCamera(501, 2, 3);
    f.step();
    require(f.isAt(501, 2, 3), "Following adds the game camera's movement");

    f.settings.freeCamera.enabled = false;
    f.step();
    require(!f.view.active && f.view.cut && !f.camera.holdsMouse(), "Off again: a cut back to the game's view");
  }

  void look() {
    Fixture f;
    f.settings.freeCamera.enabled = true;
    f.step();
    f.input.mouseRight = 900; // 90 degrees at 0.1 a step
    f.step(2);
    require(std::abs(f.view.viewToWorld[2][0] - 1) < 1e-6 && std::abs(f.view.viewToWorld[2][2]) < 1e-6,
            "The mouse turns to the right");
    f.input.mouseDown = -300;
    f.step(2);
    require(std::abs(f.view.viewToWorld[2][1] - .5) < 1e-6, "Up looks up");
    f.input.mouseDown = -5000;
    f.step(2);
    require(f.view.viewToWorld[1][1] >= 0, "It does not tip over");
    f.press({'R'});
    f.settings.freeCamera.invertY = true;
    f.press({vk::Home});
    f.input.mouseDown = 300;
    f.step(2);
    require(std::abs(f.view.viewToWorld[2][1] - .5) < 1e-6, "Inverted");
  }

  void whoGetsTheInput() {
    Fixture f;
    f.settings.freeCamera.enabled = true;
    f.step(2);
    f.press({vk::MButton});
    f.step();
    require(!f.camera.holdsMouse() && !f.camera.holdsGameInput(), "The middle button gives the game the input");
    f.hold({'W'});
    f.step(8);
    require(f.isAt(10, 20, 30), "The camera stays while the game is played");
    f.release({'W'});
    f.press({vk::MButton});
    f.step();
    require(f.camera.holdsMouse(), "And takes it back");

    f.press({vk::Control, vk::Menu, 'C'});
    f.step();
    require(f.camera.isWindowOpen() && !f.camera.holdsMouse() && f.camera.holdsGameInput(),
            "The window shows the cursor; the game gets nothing");
    f.input.wantsMouse = true;
    f.hold({vk::RButton});
    f.step();
    require(!f.camera.holdsMouse(), "The right button over the window is the window's");
    f.release({vk::RButton});
    f.input.wantsMouse = false;
    f.step();
    f.hold({vk::RButton});
    f.step();
    require(f.camera.holdsMouse() && f.camera.takeKeyboardRelease() && !f.camera.takeKeyboardRelease(),
            "Beside it, it turns the camera and frees the keyboard once");
    f.release({vk::RButton});
    f.step();
    require(!f.camera.holdsMouse(), "Until it is released");
    f.press({vk::MButton});
    require(!f.camera.isWindowOpen(), "Playing closes the window");
    f.press({vk::MButton});
    require(f.camera.isWindowOpen(), "Moving the camera opens it again");
    f.press({vk::Control, vk::Menu, 'C'});
    require(!f.camera.isWindowOpen(), "Its keys close it");

    f.input.menuOpen = true;
    f.step();
    require(!f.camera.holdsGameInput() && !f.camera.holdsMouse(), "The panel alone holds only its own input");
    f.input.menuOpen = false;
    f.settings.freeCamera.locked = true;
    f.step();
    require(f.view.active && !f.camera.holdsMouse() && !f.camera.holdsGameInput(), "Locked: the game is played");
    f.settings.freeCamera.locked = false;

    f.press({'H'});
    std::string text, detail;
    require(f.camera.isInterfaceHidden(), "H hides everything of Remix");
    f.press({'H'});
    require(!f.camera.isInterfaceHidden(), "And shows it");
    f.step();
    require(f.camera.holdsMouse(), "Still flying");
    for (int i = 0; i < 12; ++i)
      f.camera.readInput(f.input);
    require(!f.camera.holdsMouse() && !f.camera.holdsGameInput(),
            "Without a 3D scene the game's menus get their input");
    f.camera.reset();
    require(!f.camera.isActive() && !f.camera.isWindowOpen(), "A new session starts without it");
  }

  void blendsAndOrigins() {
    Fixture f;
    f.settings.freeCamera.enabled = true;
    f.settings.freeCamera.blendBackSeconds = 1;
    f.step();
    f.hold({'W'});
    f.step(64);
    f.release({'W'});
    f.camera.setWorldOrigin({0, 0, 200});
    f.game = gameCamera(10, 20, -170);
    f.step();
    require(f.isAt(10, 20, 30), "A moved origin leaves it at its place in the world");
    f.settings.freeCamera.enabled = false;
    f.step(32);
    require(f.view.active && !f.camera.holdsMouse() && f.isAt(10, 20, -70, 10), "It glides back");
    f.step(33);
    require(!f.view.active && !f.view.cut, "And ends in the game's view without a cut");
  }

  void paths(const char *folder) {
    Fixture f;
    f.camera.setFolders(folder, folder);
    f.settings.freeCamera.enabled = true;
    f.step();
    f.press({'N'});
    f.hold({'W'});
    f.step(64);
    f.release({'W'});
    f.press({'N'});
    f.press({'P'});
    f.step(int(1.5 / frame));
    require(f.view.viewToWorld[3][2] > 100 && f.view.viewToWorld[3][2] < 160, "Halfway along the path");
    f.step(int(2 / frame));
    require(f.isAt(10, 20, 230, .01), "The path ends at its last key");
  }

  void keys() {
    auto &io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_W, true);
    io.AddKeyEvent(ImGuiKey_LeftShift, true);
    io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
    ImGui::NewFrame();
    ui::FreeCamera::Input input;
    ui::readKeys(input);
    ImGui::Render();
    require(input.held['W'] && input.pressed['W'] && input.held[vk::LShift] && input.held[vk::Shift] &&
                !input.held[0xA1] && input.pressed[vk::MButton],
            "ImGui's keys by virtual key");
    ImGui::NewFrame();
    input = {};
    ui::readKeys(input);
    ImGui::Render();
    require(input.held['W'] && !input.pressed['W'], "A held key is pressed once");
    io.ClearInputKeys();
    io.ClearInputMouse();
    require(ui::virtualKeyOf(REMIXAPI_KEY_F12) == 0x7B && ui::virtualKeyOf(REMIXAPI_KEY_PAGE_DOWN) == 0x22 &&
                ui::virtualKeyOf(REMIXAPI_KEY_RIGHT) == 0x27 && ui::virtualKeyOf(REMIXAPI_KEY_UP) == 0x26 &&
                ui::virtualKeyOf(REMIXAPI_KEY_RIGHT_ALT) == 0xA5 && ui::virtualKeyOf(REMIXAPI_KEY_UNKNOWN) == 0,
            "The API's keys by virtual key");
  }

  // Every tab, clicked in turn.
  void window(const char *folder) {
    Fixture f;
    f.camera.setFolders(folder, folder);
    f.settings.freeCamera.enabled = true;
    f.settings.freeCamera.guideThirds = f.settings.freeCamera.guideCenter = f.settings.freeCamera.guideSafeArea = true;
    f.settings.freeCamera.guideFrameShape = config::FreeCameraSettings::FrameShape::CinemaWide;
    f.step();
    f.press({'N'});
    f.camera.openWindow();
    auto &io = ImGui::GetIO();
    const auto draw = [&] {
      f.step();
      ImGui::NewFrame();
      auto edited = f.settings;
      f.camera.drawGuides();
      f.camera.drawNote();
      const auto request = f.camera.drawWindow(edited, {}, false);
      ImGui::Render();
      require(edited == f.settings && request == ui::FreeCamera::MenuRequest::None, "Drawing changes nothing");
    };
    draw();
    draw();
    ImGuiWindow *w = ImGui::FindWindowByName("Camera###Remix Camera Window");
    require(w, "The window is drawn");
    auto *bar = ImGui::GetCurrentContext()->TabBars.GetByKey(w->GetID("Camera Tabs"));
    require(bar && bar->Tabs.Size == 4, "Four tabs");
    for (int i = 0; i < 4; ++i) {
      ImGui::TabBarQueueFocus(bar, &bar->Tabs[i]);
      for (int n = 0; n < 3; ++n)
        draw();
      require(bar->SelectedTabId == bar->Tabs[i].ID, "A tab opens");
    }
    io.AddMousePosEvent(-1, -1);
    require(!f.camera.describeState().empty(), "The state in words");
  }

  void files(const char *folder) {
    const ui::CameraFiles files{folder, "free camera test"};
    require(files.write("A \xC3\xA9.campath", "text\n") && files.exists("A \xC3\xA9.campath"), "A file is written");
    std::string text;
    require(files.read("A \xC3\xA9.campath", text) && text == "text\n", "And read");
    require(files.list(".campath") == std::vector<std::string>{"A \xC3\xA9"}, "And listed, without a leftover");
    require(!files.read("none", text), "A missing file");
    // Without a folder of its own: beside the profiles, and what lies beside
    // the executable is found too, but never written.
    const auto base = std::filesystem::path(folder) / "camera base",
               data = std::filesystem::path(folder) / "camera data";
    std::filesystem::remove_all(base); // from an earlier run
    std::filesystem::remove_all(data);
    const ui::CameraFiles beside{base, "CameraPaths", data}, standard{base, "", data};
    require(beside.write("old.campath", "old") && beside.write("both.campath", "old") &&
                standard.write("both.campath", "new") && standard.write("new.campath", "new"),
            "Files in both places");
    require(standard.folder() == data / "CameraPaths" && beside.folder() == base / "CameraPaths", "The two places");
    require(standard.list(".campath") == std::vector<std::string>{"both", "new", "old"}, "Each name once");
    require(standard.read("old.campath", text) && text == "old" && standard.read("both.campath", text) && text == "new",
            "The new place counts first");
    require(standard.write("old.campath", "changed") && standard.read("old.campath", text) && text == "changed" &&
                beside.read("old.campath", text) && text == "old",
            "A change leaves the old file as it is");
    require(!beside.exists("new.campath"), "A folder of one's own stands alone");
    require(ui::CameraFiles::cleanName("a/b:c. ") == "a_b_c", "Names for files");
  }
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "Expected isolated config directory");
  startAndMove();
  look();
  whoGetsTheInput();
  blendsAndOrigins();
  paths(argv[1]);
  files(argv[1]);

  ImGui::CreateContext();
  auto &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigInputTrickleEventQueue = false;
  io.DisplaySize = ImVec2(1280, 900);
  unsigned char *pixels;
  int width, height;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
  keys();
  window(argv[1]);
  ImGui::DestroyContext();
  std::puts("Free camera: passed");
}
