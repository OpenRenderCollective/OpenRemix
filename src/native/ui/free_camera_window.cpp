/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
// The camera window (documentation/FreeCamera.md, "The camera window").

#include "ui/camera_widgets.h"
#include "ui/free_camera.h"
#include "ui/free_camera_input.h"
#include <algorithm>
#include <cmath>
#include <imgui.h>

namespace remix::ui {
  using namespace scene::free_camera;
  using config::describeKeys;
  using config::includesKeys;
  using FrameShape = config::FreeCameraSettings::FrameShape;
  using WorldUp = config::FreeCameraSettings::WorldUp;

  namespace {
    constexpr const char *kWindowTitle = "Camera###Remix Camera Window";
    // Sizes are in multiples of the font size.
    constexpr ImVec2 kWindowSize{30.f, 36.f};
    constexpr ImVec2 kWindowMinSize{20.f, 12.f};
    constexpr float kWindowMargin = 2.f;
    constexpr float kWidgetWidthRatio = 0.45f;
    constexpr ImU32 kOutsideColor = IM_COL32(0, 0, 0, 190);
    constexpr ImU32 kGuideColor = IM_COL32(255, 255, 255, 170);
    constexpr ImU32 kGuideEdgeColor = IM_COL32(0, 0, 0, 70);
    const ImVec4 kWarningColor{1.f, 0.75f, 0.3f, 1.f};

    // Returns the width of the picture in heights, or 0 for the whole screen.
    double aspectRatioOf(FrameShape shape) {
      switch (shape) {
      case FrameShape::Wide:
        return 16.0 / 9.0;
      case FrameShape::Cinema:
        return 1.85;
      case FrameShape::CinemaWide:
        return 2.39;
      case FrameShape::Classic:
        return 4.0 / 3.0;
      case FrameShape::Square:
        return 1.0;
      case FrameShape::Upright:
        return 9.0 / 16.0;
      case FrameShape::Screen:
        break;
      }
      return 0.0;
    }

    constexpr int kLensPresets[] = {14, 18, 24, 35, 50, 85, 135, 200};

    // Something that a key does, and the option with its keys.
    struct KeyFunction {
      const char *label;
      config::KeyCombination *keys;
    };

    config::KeyCombination keysOf(uint32_t key, uint32_t modifiers) {
      config::KeyCombination keys;
      const uint8_t virtualKey = virtualKeyOf(remixapi_Key(key));
      if (!virtualKey)
        return keys;
      if (modifiers & 1)
        keys.push_back(config::vk::Menu);
      if (modifiers & 2)
        keys.push_back(config::vk::Control);
      if (modifiers & 4)
        keys.push_back(config::vk::Shift);
      keys.push_back(virtualKey);
      return keys;
    }

    // A text field whose keys apply once it is left and all names are keys.
    void drawKeys(const char *label, config::KeyCombination &keys) {
      field(label, [&](const char *id) {
        static ImGuiID editedField = 0;
        static std::string edited;
        const ImGuiID field = ImGui::GetID(id);
        std::string text = editedField == field ? edited : config::formatKeys(keys);
        ImGui::SetNextItemWidth(-FLT_MIN);
        editText(id, "No key", text);
        if (ImGui::IsItemActive()) {
          editedField = field;
          edited = text;
        } else if (editedField == field) {
          editedField = 0;
        }
        const bool isLeft = ImGui::IsItemDeactivatedAfterEdit();
        const bool applies = isLeft && config::parseKeys(text, keys);
        config::KeyCombination unused;
        if (!config::parseKeys(text, unused)) {
          ImGui::TextColored(kWarningColor, "This is not a key that Remix knows.");
        }
        return applies;
      });
    }

    void showKeyClash(const std::string &keys, const char *function,
                      const char *result = "Both happen when you press it.") {
      ImGui::PushStyleColor(ImGuiCol_Text, kWarningColor);
      ImGui::TextWrapped("%s", join("Careful: ", keys, " is also the key for \"", function, "\". ", result).c_str());
      ImGui::PopStyleColor();
    }
  } // namespace

  std::string FreeCamera::describeState() const {
    if (m_state == State::Off) {
      return options().enabled ? "The free camera starts as soon as the game shows a 3D scene."
                               : "You see the game's own camera.";
    }
    if (m_state == State::BlendingBack) {
      return "The view is gliding back to the game's camera.";
    }
    if (m_pathEditor.isPlaying()) {
      return m_playsGame
                 ? "The camera moves along its path while you play the game."
                 : join("The camera moves along its path. Press ", describeKeys(options().keyPlayPath), " to stop it.");
    }
    if (m_pathEditor.isRecording()) {
      return join("Your movement is being recorded as a path. Press ", describeKeys(options().keyRecordPath),
                  " to stop.");
    }
    if (options().locked) {
      return m_isWindowOpen ? "The camera is locked in place. Close this window to play the game."
                            : "The camera is locked in place. The keyboard and mouse play the game.";
    }
    if (m_glide.has_value()) {
      return "The camera is gliding to a saved position.";
    }
    if (m_playsGame) {
      return "You are playing the game. The camera stays where it is.";
    }
    return m_isWindowOpen ? "You are moving the camera. Hold the right mouse button outside of this window to look "
                            "around, or close the "
                            "window to look around without it."
                          : "You are moving the camera.";
  }

  FreeCamera::MenuRequest FreeCamera::drawWindow(config::Settings &all, const config::PanelState &panel,
                                                 bool isMenuOpen) {
    config::FreeCameraSettings &settings = all.freeCamera;

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + kWindowMargin * em, viewport->Pos.y + kWindowMargin * em),
                            ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(kWindowSize.x * em, kWindowSize.y * em), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(kWindowMinSize.x * em, kWindowMinSize.y * em),
        ImVec2(std::max(viewport->Size.x, kWindowMinSize.x * em), std::max(viewport->Size.y, kWindowMinSize.y * em)));

    if (m_state == State::Flying && options().showPathInWorld) {
      m_pathEditor.showInWorld(getCameraForPath());
    }

    MenuRequest request = MenuRequest::None;
    bool staysOpen = true;
    if (ImGui::Begin(kWindowTitle, &staysOpen)) {
      ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * kWidgetWidthRatio);
      request = drawHeader(settings, isMenuOpen);

      if (ImGui::BeginTabBar("Camera Tabs")) {
        const auto showTab = [](const char *name, const auto &showContent) {
          if (ImGui::BeginTabItem(name)) {
            // Only the tab's content scrolls.
            if (ImGui::BeginChild(name)) {
              ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * kWidgetWidthRatio);
              showContent();
              ImGui::PopItemWidth();
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
          }
        };
        showTab("Move", [&] { drawMoveTab(settings, panel); });
        showTab("Lens", [&] { drawLensTab(); });
        showTab("Path", [&] { m_pathEditor.show(getCameraForPath(), files(), settings); });
        showTab("View", [&] { drawViewTab(settings); });
        ImGui::EndTabBar();
      }
      ImGui::PopItemWidth();
    }
    ImGui::End();

    if (!staysOpen) {
      closeWindow();
    }
    return request;
  }

  FreeCamera::MenuRequest FreeCamera::drawHeader(config::FreeCameraSettings &settings, bool isMenuOpen) {
    MenuRequest request = MenuRequest::None;
    const ImGuiStyle &style = ImGui::GetStyle();
    const ImVec2 buttonSize{(ImGui::GetContentRegionAvail().x - 2.f * style.ItemSpacing.x) / 3.f, 0.f};

    if (ImGui::Button(settings.enabled ? "Stop Free Camera" : "Start Free Camera", buttonSize)) {
      settings.enabled = !settings.enabled;
    }
    ImGui::SameLine();
    if (ImGui::Button(isMenuOpen ? "Hide Remix Menu" : "Show Remix Menu", buttonSize)) {
      request = isMenuOpen ? MenuRequest::Hide : MenuRequest::Show;
    }
    ImGui::SameLine();
    if (ImGui::Button("Close", buttonSize)) {
      closeWindow();
    }
    tooltip(join("Closes this window. The free camera stays on. ", describeKeys(options().keyToggleWindow),
                 " opens the window again.")
                .c_str());

    ImGui::TextWrapped("%s", describeState().c_str());

    const bool isFlying = m_state == State::Flying;
    ImGui::BeginDisabled(!isFlying || options().locked);
    if (ImGui::Button("Play the Game", buttonSize)) {
      switchControls();
      request = isMenuOpen ? MenuRequest::Hide : MenuRequest::None;
    }
    ImGui::EndDisabled();
    tooltip(
        join("Closes this window and gives the keyboard and mouse to the game, while the camera stays where it is. ",
             "Press ", describeKeys(options().keySwitchControls), " to come back.")
            .c_str());
    ImGui::SameLine();
    Checkbox("Lock the Camera in Place", &settings.locked);

    return request;
  }

  void FreeCamera::drawMoveTab(config::FreeCameraSettings &settings, const config::PanelState &panel) {
    const bool isFlying = m_state == State::Flying;

    ImGui::BeginDisabled(!isFlying);
    if (ImGui::Button("Jump to Game Camera")) {
      m_jumpToGameCamera = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Level the Horizon")) {
      levelHorizon(m_pose, getWorldUp(), m_convention);
    }
    {
      const Vector3d worldUp = getWorldUp();
      const double roll = rollOf(axesOf(m_pose, m_convention), worldUp, m_convention);
      float degrees = static_cast<float>(roll / kDegreesToRadians);
      if (SliderFloat("Lean", &degrees, -180.f, 180.f, "%.1f degrees", ImGuiSliderFlags_AlwaysClamp)) {
        turnLevel(m_pose, 0.0, 0.0, degrees * kDegreesToRadians - roll, worldUp, m_convention);
      }
    }
    ImGui::EndDisabled();

    if (Panel section{"Saved Positions", ImGuiTreeNodeFlags_DefaultOpen}) {
      drawSavedPositions(settings);
    }

    if (Panel section{"Exact Numbers"}) {
      drawExactNumbers();
    }

    if (Panel section{"Speed", ImGuiTreeNodeFlags_DefaultOpen}) {
      DragFloat("Movement Speed", &settings.speed, 0.1f, 0.f, 5000.0f, "%.3f");
      if (isFlying && m_speedFactor != 1.0) {
        ImGui::TextWrapped("The mouse wheel changed the speed to %.2f times this value.", m_speedFactor);
        if (ImGui::Button("Reset the Mouse Wheel's Change")) {
          m_speedFactor = 1.0;
        }
      }
      SliderFloat("Movement Smoothing (seconds)", &settings.movementSmoothing, 0.f, 2.f, "%.2f",
                  ImGuiSliderFlags_AlwaysClamp);
      DragFloat("Turning Speed With the Mouse", &settings.mouseSensitivity, 0.001f, 0.f, 2.0f, "%.3f",
                ImGuiSliderFlags_AlwaysClamp);
      DragFloat("Turning Speed With Keys", &settings.turningSpeed, 0.01f, 0.f, 3.0f, "%.3f");
      SliderFloat("Turn Smoothing (seconds)", &settings.turnSmoothing, 0.f, 2.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    }

    if (Panel section{"How the Camera Moves", ImGuiTreeNodeFlags_DefaultOpen}) {
      Checkbox("Keep the Horizon Level", &settings.keepHorizonLevel);
      Checkbox("Stay at the Same Height When Moving Forward", &settings.moveForwardLevel);
      Checkbox("Follow the Game Camera's Movement", &settings.followGameCamera);
      Checkbox("Invert Looking Up and Down", &settings.invertY);
      int worldUp = int(settings.worldUp);
      if (Combo("World Up Direction", &worldUp, "From the Game Settings\0Y\0Z\0"))
        settings.worldUp = WorldUp(worldUp);
    }

    if (Panel section{"Start and Stop"}) {
      SliderFloat("Glide Back to the Game Camera (seconds)", &settings.blendBackSeconds, 0.f, kMaxBlendBackSeconds,
                  "%.1f", ImGuiSliderFlags_AlwaysClamp);
      if (hasStartOffset()) {
        ImGui::TextWrapped(
            "The saved settings hold a start offset, so the free camera starts away from the game's camera.");
        if (ImGui::Button("Clear the Saved Start Offset")) {
          settings.startPosition = {0, 0, 0};
          settings.startYaw = 0;
          settings.startPitch = 0;
        }
      } else {
        ImGui::TextWrapped("The free camera starts where the game's camera is.");
      }
    }

    if (Panel section{"Game Input"}) {
      drawGameInput(settings);
    }
    if (Panel section{"Gamepad"}) {
      drawGamepad(settings);
    }
    if (Panel section{"Keys"}) {
      drawKeySettings(settings, panel);
    }
  }

  void FreeCamera::drawSavedPositions(config::FreeCameraSettings &settings) {
    if (!m_hasLoadedPositions) {
      loadSavedPositions();
    }
    const bool isFlying = m_state == State::Flying;

    editText("##New Position", "Name of the new position", m_newPositionName);
    ImGui::SameLine();
    ImGui::BeginDisabled(!isFlying);
    if (ImGui::Button("Save This Position")) {
      m_savedPositions.push_back(
          {m_newPositionName.empty() ? join("Position ", m_savedPositions.size() + 1) : m_newPositionName, getShot()});
      m_newPositionName.clear();
      storeSavedPositions();
    }
    ImGui::EndDisabled();
    tooltip(join("Keeps where the camera is, where it looks and its lens, in ", files().folderName(), ".").c_str());
    if (m_savedPositions.empty()) {
      ImGui::TextWrapped("There are no saved positions yet.");
    } else {
      SliderFloat("Glide Time (seconds)", &settings.glideSeconds, 0.f, kMaxGlideSeconds, "%.1f",
                  ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
      if (!isFlying) {
        ImGui::TextWrapped("Start the free camera to go to a position.");
      }
    }

    std::optional<size_t> deleted;
    for (size_t i = 0; i < m_savedPositions.size(); i++) {
      ImGui::PushID(static_cast<int>(i));
      editText("##Name", "Name", m_savedPositions[i].name);
      if (ImGui::IsItemDeactivatedAfterEdit()) {
        storeSavedPositions();
      }
      ImGui::BeginDisabled(!isFlying);
      ImGui::SameLine();
      if (ImGui::Button("Jump")) {
        goTo(m_savedPositions[i].shot, 0.0);
      }
      tooltip("Moves the camera there at once.");
      ImGui::SameLine();
      if (ImGui::Button("Glide")) {
        goTo(m_savedPositions[i].shot, settings.glideSeconds);
      }
      tooltip("Moves the camera there in a straight line over the glide time. Moving the camera with the keys stops "
              "the glide.");
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (ImGui::Button("Delete")) {
        deleted = i;
      }
      ImGui::PopID();
    }
    if (deleted.has_value()) {
      m_deletedPosition = {*deleted, m_savedPositions[*deleted]};
      m_savedPositions.erase(m_savedPositions.begin() + *deleted);
      storeSavedPositions();
    }

    if (m_deletedPosition.has_value() &&
        ImGui::Button(join("Bring Back \"", m_deletedPosition->second.name, "\"###Bring Back").c_str())) {
      const size_t index = std::min(m_deletedPosition->first, m_savedPositions.size());
      m_savedPositions.insert(m_savedPositions.begin() + index, m_deletedPosition->second);
      m_deletedPosition.reset();
      storeSavedPositions();
    }
    if (!m_positionsProblem.empty()) {
      ImGui::TextWrapped("%s", m_positionsProblem.c_str());
    }
  }

  void FreeCamera::drawExactNumbers() {
    const bool canMove = m_state == State::Flying && !m_pathEditor.isPlaying();
    ImGui::BeginDisabled(!canMove);
    // A typed number applies when Enter is pressed or the field is left, not with every digit.
    const auto numberField = [this](const char *label, double current, const char *format, const auto &apply) {
      double number = current;
      if (ImGui::InputDouble(label, &number, 0.0, 0.0, format)) {
        m_typedNumber = number;
      }
      if (ImGui::IsItemDeactivatedAfterEdit() && std::abs(m_typedNumber) <= camera_text::kMaxNumber) {
        apply(m_typedNumber);
      }
    };

    CameraShot shot = getShot();
    const Vector3d worldUp = getWorldUp();
    const CameraAxes axes = axesOf(shot.pose, m_convention);
    LevelAngles angles = levelAnglesOf(axes, worldUp);
    const double roll = rollOf(axes, worldUp, m_convention);
    const auto turnTo = [&](const LevelAngles &newAngles, double newRoll) {
      setLevelAngles(shot.pose, newAngles, newRoll, worldUp, m_convention);
      goTo(shot, 0.0);
    };

    static constexpr const char *kAxisLabels[] = {"Position X", "Position Y", "Position Z"};
    for (size_t axis = 0; axis < 3; axis++) {
      numberField(kAxisLabels[axis], shot.pose.position[axis], "%.3f", [&](double number) {
        shot.pose.position[axis] = number;
        goTo(shot, 0.0);
      });
    }
    numberField("Heading (degrees)", headingAngleOf(angles.heading, worldUp, m_convention) / kDegreesToRadians, "%.3f",
                [&](double number) {
                  turnTo({headingFromAngle(number * kDegreesToRadians, worldUp, m_convention), angles.tilt}, roll);
                });
    numberField("Tilt Up (degrees)", angles.tilt / kDegreesToRadians, "%.3f",
                [&](double number) { turnTo({angles.heading, number * kDegreesToRadians}, roll); });
    numberField("Lean Right (degrees)", roll / kDegreesToRadians, "%.3f",
                [&](double number) { turnTo(angles, number * kDegreesToRadians); });
    numberField("Field of View (degrees)", getFieldOfView() / kDegreesToRadians, "%.3f",
                [&](double number) { setFieldOfView(number * kDegreesToRadians); });
    ImGui::EndDisabled();
    ImGui::TextWrapped("The position is in the game's world. Press Enter or leave the field to move the camera.");
  }

  void FreeCamera::drawGameInput(config::FreeCameraSettings &settings) {
    Checkbox("Hold Back Game Input While Moving the Camera", &settings.holdGameInput);
    if (!settings.holdGameInput) {
      ImGui::TextWrapped("The game also gets your keys and mouse while you move the camera.");
    } else if (!m_canHoldGameInput) {
      ImGui::TextWrapped(
          "Remix cannot hold back input in this game at the moment, so your keys and mouse move the camera "
          "and the player. Turn on the next setting to try it.");
    } else {
      ImGui::TextWrapped("The game gets no keys and mouse while you move the camera. A few games read them in a way "
                         "that cannot be held back.");
    }
    if (settings.holdGameInput) {
      Checkbox("Also in Games That Own Their Window", &settings.holdInputInNativeHosts);
      tooltip("Remix then takes the keyboard and mouse out of the game window's messages while you move the camera. "
              "Off, only games that read their input through Remix lose it.");
    }
  }

  void FreeCamera::drawGamepad(config::FreeCameraSettings &settings) {
    Checkbox("Move the Camera With a Gamepad", &settings.useGamepad);
    if (!settings.useGamepad) {
      return;
    }
    if (m_state == State::Flying && !m_playsGame) {
      ImGui::TextWrapped("%s", m_gamepad.isConnected()
                                   ? "A gamepad is connected."
                                   : "No gamepad was found. Remix looks for one every two seconds.");
    }
    ImGui::TextWrapped(
        "Left stick: move. Right stick: look around. Right and left trigger: up and down. Shoulder buttons: lean. "
        "D-pad up and down: faster and slower. D-pad right and left: zoom in and out.");
    ImGui::TextWrapped("Remix cannot keep the gamepad from the game, so the player character may move too.");
  }

  void FreeCamera::drawLensTab() {
    ImGui::TextWrapped("These settings last until the free camera is turned off.");
    ImGui::BeginDisabled(m_state != State::Flying);

    float degrees = static_cast<float>(getFieldOfView() / kDegreesToRadians);
    const std::string format = join("%.0f degrees (", std::lround(focalLengthOf(getFieldOfView())), " mm)");
    if (SliderFloat("Field of View", &degrees, static_cast<float>(kMinFieldOfView / kDegreesToRadians),
                    static_cast<float>(kMaxFieldOfView / kDegreesToRadians), format.c_str(),
                    ImGuiSliderFlags_AlwaysClamp)) {
      setFieldOfView(degrees * kDegreesToRadians);
    }
    tooltip("The height of the view as an angle. Beside it is the matching lens of a full-frame camera.");
    ImGui::BeginDisabled(!m_fieldOfView.has_value());
    if (ImGui::Button("Use the Game's Field of View")) {
      setFieldOfView(m_gameFieldOfView);
      m_fieldOfView.reset();
    }
    ImGui::EndDisabled();

    ImGui::TextUnformatted("Lenses:");
    for (const int focalLength : kLensPresets) {
      const std::string label = join(focalLength, " mm");
      const float width = ImGui::CalcTextSize(label.c_str()).x + 2.f * ImGui::GetStyle().FramePadding.x;
      ImGui::SameLine();
      if (ImGui::GetContentRegionAvail().x < width) {
        ImGui::NewLine();
      }
      if (ImGui::Button(label.c_str())) {
        setFieldOfView(fieldOfViewOf(focalLength));
      }
    }

    Checkbox("Keep the Subject's Size While Zooming (Dolly Zoom)", &m_keepsSubjectSize);
    tooltip("The camera moves closer or away while you change the field of view, so the subject stays as large and the "
            "background seems to move.");
    if (m_keepsSubjectSize) {
      DragFloat("Distance to the Subject (meters)", &m_subjectMeters, 0.02f, 0.05f, 10000.f, "%.2f",
                ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
    }

    ImGui::EndDisabled();
  }

  void FreeCamera::drawGuides() const {
    const bool hasThirds = options().guideThirds;
    const bool hasCenter = options().guideCenter;
    const bool hasSafeArea = options().guideSafeArea;
    const double aspectRatio = aspectRatioOf(options().guideFrameShape);
    if (m_state != State::Flying || !(hasThirds || hasCenter || hasSafeArea || aspectRatio > 0.0)) {
      return;
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImDrawList *drawList = ImGui::GetBackgroundDrawList();
    const ImVec2 origin = viewport->Pos;
    const ImVec2 size = viewport->Size;
    const ScreenRect frame =
        aspectRatio > 0.0 ? fitFrame(size.x, size.y, aspectRatio) : ScreenRect{0.0, 0.0, size.x, size.y};
    // Takes a place in the picture, from 0 to 1.
    const auto at = [&](double x, double y) {
      return ImVec2(origin.x + static_cast<float>(frame.left + x * (frame.right - frame.left)),
                    origin.y + static_cast<float>(frame.top + y * (frame.bottom - frame.top)));
    };
    const ImVec2 topLeft = at(0.0, 0.0);
    const ImVec2 bottomRight = at(1.0, 1.0);
    const ImVec2 end{origin.x + size.x, origin.y + size.y};

    // At most two of these have a size.
    drawList->AddRectFilled(origin, ImVec2(topLeft.x, end.y), kOutsideColor);
    drawList->AddRectFilled(ImVec2(bottomRight.x, origin.y), end, kOutsideColor);
    drawList->AddRectFilled(origin, ImVec2(end.x, topLeft.y), kOutsideColor);
    drawList->AddRectFilled(ImVec2(origin.x, bottomRight.y), end, kOutsideColor);

    const float thickness = std::max(std::round(size.y / 1080.f), 1.f);
    // A dark edge keeps the lines visible on a bright picture.
    const auto drawLine = [&](const ImVec2 &a, const ImVec2 &b) {
      drawList->AddLine(a, b, kGuideEdgeColor, 3.f * thickness);
      drawList->AddLine(a, b, kGuideColor, thickness);
    };
    if (hasThirds) {
      for (const double part : {1.0 / 3.0, 2.0 / 3.0}) {
        drawLine(at(part, 0.0), at(part, 1.0));
        drawLine(at(0.0, part), at(1.0, part));
      }
    }
    if (hasCenter) {
      const ImVec2 center = at(0.5, 0.5);
      const float reach = 0.02f * size.y;
      drawLine(ImVec2(center.x - reach, center.y), ImVec2(center.x + reach, center.y));
      drawLine(ImVec2(center.x, center.y - reach), ImVec2(center.x, center.y + reach));
    }
    if (hasSafeArea) {
      for (const double margin : {0.05, 0.1}) {
        drawList->AddRect(at(margin, margin), at(1.0 - margin, 1.0 - margin), kGuideEdgeColor, 0.f, 0, 3.f * thickness);
        drawList->AddRect(at(margin, margin), at(1.0 - margin, 1.0 - margin), kGuideColor, 0.f, 0, thickness);
      }
    }
  }

  void FreeCamera::drawNote() const {
    std::string text, detail;
    if (!getNote(text, detail)) {
      return;
    }
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->Pos.x + 0.5f * viewport->Size.x, viewport->Pos.y + 0.06f * viewport->Size.y), ImGuiCond_Always,
        ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowBgAlpha(.8f);
    if (ImGui::Begin("Camera Note", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav)) {
      ImGui::TextUnformatted(text.c_str());
      if (!detail.empty()) {
        ImGui::TextUnformatted(detail.c_str());
      }
    }
    ImGui::End();
  }

  void FreeCamera::drawViewTab(config::FreeCameraSettings &settings) {
    if (Panel section{"Clean Picture", ImGuiTreeNodeFlags_DefaultOpen}) {
      ImGui::BeginDisabled(m_state != State::Flying || options().locked);
      if (ImGui::Button("Hide Everything From Remix")) {
        hideInterface();
      }
      ImGui::EndDisabled();
      ImGui::TextWrapped(
          "This hides this window, the menu, the guides, the path and all notes. Press %s to bring them back. "
          "Screenshots are clean without it.",
          describeKeys(options().keyHideInterface).c_str());
      ImGui::TextWrapped("The game's own interface, such as its health bar, stays in the picture. Turn it off in the "
                         "game if it offers that.");
    }
    if (Panel section{"Guides", ImGuiTreeNodeFlags_DefaultOpen}) {
      int shape = int(settings.guideFrameShape);
      if (Combo("Shape of the Picture", &shape,
                "The Whole Screen\00016:9 (Video)\0001.85:1 (Cinema)\0002.39:1 (Wide Cinema)\0004:3 (Classic)\0001:1 "
                "(Square)\0009:16 (Phone)\0"))
        settings.guideFrameShape = FrameShape(shape);
      Checkbox("Lines at the Thirds", &settings.guideThirds);
      Checkbox("Center Mark", &settings.guideCenter);
      Checkbox("Safe Area (90 and 80 Percent)", &settings.guideSafeArea);
      ImGui::TextWrapped("Guides help you to frame the picture. They are not in screenshots, so a screenshot always "
                         "shows the whole screen.");
    }
    Checkbox("Hide the First-Person Weapon and Hands", &settings.hideViewModel);
  }

  void FreeCamera::drawKeySettings(config::FreeCameraSettings &settings, const config::PanelState &panel) {
    const KeyFunction cameraKeys[] = {
        {"Move Forward", &settings.keyMoveForward},
        {"Move Back", &settings.keyMoveBack},
        {"Move Left", &settings.keyMoveLeft},
        {"Move Right", &settings.keyMoveRight},
        {"Move Up", &settings.keyMoveUp},
        {"Move Down", &settings.keyMoveDown},
        {"Move Faster (Hold)", &settings.keyMoveFaster},
        {"Move Slower (Hold)", &settings.keyMoveSlower},
        {"Look Up", &settings.keyPitchDown},
        {"Look Down", &settings.keyPitchUp},
        {"Look Left", &settings.keyYawLeft},
        {"Look Right", &settings.keyYawRight},
        {"Lean Left", &settings.keyRollLeft},
        {"Lean Right", &settings.keyRollRight},
        {"Level the Horizon", &settings.keyLevelHorizon},
        {"Jump to the Game's Camera", &settings.keyJumpToGameCamera},
        {"Switch Between Camera and Game", &settings.keySwitchControls},
        {"Open or Close This Window", &settings.keyToggleWindow},
        {"Play or Stop the Path", &settings.keyPlayPath},
        {"Add a Key to the Path", &settings.keyAddPathKey},
        {"Start or Stop Recording a Path", &settings.keyRecordPath},
        {"Hide or Show Everything From Remix", &settings.keyHideInterface},
    };
    // The panel's own shortcuts (config::PanelState) act before the camera's keys.
    const struct {
      const char *label;
      config::KeyCombination keys;
    } panelKeys[] = {
        {"Open or Close the Remix Menu", keysOf(panel.menuKey, panel.menuModifiers)},
        {"Take a Screenshot", keysOf(panel.screenshotKey, panel.screenshotModifiers)},
        {"Capture the Scene", keysOf(panel.sceneCaptureKey, panel.sceneCaptureModifiers)},
    };
    ImGui::TextWrapped(
        "Write key names with commas between them, such as CTRL, ALT, C. An empty field turns the key off.");
    for (const KeyFunction &function : cameraKeys) {
      drawKeys(function.label, *function.keys);
      const config::KeyCombination &keys = *function.keys;
      for (const KeyFunction &other : cameraKeys) {
        if (other.keys != function.keys && includesKeys(keys, *other.keys) && includesKeys(*other.keys, keys)) {
          showKeyClash(describeKeys(*other.keys), other.label);
        }
      }
      for (const auto &other : panelKeys) {
        if (includesKeys(keys, other.keys) && includesKeys(other.keys, keys)) {
          showKeyClash(describeKeys(other.keys), other.label, "Choose another key to use it for the camera.");
        }
      }
    }
  }
} // namespace remix::ui
