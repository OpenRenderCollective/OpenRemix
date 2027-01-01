#include "ui/free_camera_overlay.h"
#include "ui/free_camera_input.h"
#include <cmath>
#include <imgui.h>

namespace remix::ui {
  void stepFreeCamera(FreeCamera &camera, NativeResources &scene) {
    const double seconds = camera.takeFrameSeconds();
    scene::FreeCameraView view;
    if (scene.perspectiveCamera()) {
      const auto &origin = scene.sceneOrigin();
      camera.setWorldOrigin({origin[0], origin[1], origin[2]});
      const auto &projection = scene.authoredProjection();
      const double fieldOfView = 2 * std::atan(1 / std::max(std::abs(double(projection[5])), 1e-6));
      const bool isViewed = scene.pendingDrawCount() != 0 || camera.takeViewChange(scene.worldCameraSetups());
      view = camera.update(scene::free_camera::affineInverse(scene::widen(scene.authoredView())), projection[11] > 0,
                           fieldOfView, seconds, isViewed);
    } else {
      camera.updateWithoutView();
    }
    scene.applyFreeCamera(view);
  }

  bool readFreeCamera(FreeCamera &camera, RemixSdlWindow &window, const config::Settings &settings, bool isMenuOpen,
                      bool isPaused) {
    FreeCamera::Input input;
    readKeys(input);
    input.menuOpen = isMenuOpen;
    input.paused = isPaused;
    input.inForeground = window.inForeground();
    input.canHoldGameInput = window.canHoldInput(settings.freeCamera.holdInputInNativeHosts);
    window.takeMouseMovement(input.mouseRight, input.mouseDown);

    // The menu brings everything of Remix back.
    if (isMenuOpen && camera.isInterfaceHidden())
      camera.showInterface();
    const bool wasWindowOpen = camera.isWindowOpen();
    camera.readInput(input);
    if (camera.takeKeyboardRelease())
      ImGui::SetWindowFocus(nullptr);
    return isMenuOpen && !camera.isInterfaceHidden() && (wasWindowOpen || !camera.isWindowOpen());
  }

  bool drawFreeCamera(FreeCamera &camera, config::Profiles &profiles, bool isMenuOpen, bool isScreenshot) {
    if (isScreenshot)
      return isMenuOpen;
    if (!camera.isInterfaceHidden())
      camera.drawGuides();
    if (camera.isWindowOpen()) {
      auto settings = profiles.current();
      const auto request = camera.drawWindow(settings, profiles.panel(), isMenuOpen);
      if (!(settings == profiles.current()))
        profiles.edit(settings);
      if (request != FreeCamera::MenuRequest::None)
        isMenuOpen = request == FreeCamera::MenuRequest::Show;
      isMenuOpen &= !camera.isInterfaceHidden();
    }
    camera.drawNote();
    if (camera.holdsMouse())
      ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    return isMenuOpen;
  }

  void holdFreeCameraInput(const FreeCamera &camera, RemixSdlWindow &window, const config::Settings &settings,
                           bool isMenuOpen) {
    const auto &io = ImGui::GetIO();
    const bool showsUi = isMenuOpen || camera.isWindowOpen();
    // The camera window holds the game's input like the panel does, and all of
    // it while the camera moves.
    window.setGuiCapture(camera.holdsGameInput() || (showsUi && io.WantCaptureKeyboard),
                         camera.holdsGameInput() || camera.isWindowOpen() || (showsUi && io.WantCaptureMouse));
    window.syncTextInput(showsUi && io.WantTextInput);
    using MouseUse = RemixSdlWindow::MouseUse;
    window.holdInput(camera.holdsMouse()     ? MouseUse::HideCursor
                     : camera.isWindowOpen() ? MouseUse::ShowCursor
                                             : MouseUse::Host,
                     camera.holdsGameInput(), settings.freeCamera.holdInputInNativeHosts);
  }
} // namespace remix::ui
