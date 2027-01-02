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
#pragma once
#include "runtime/profiles.h"
#include "scene/free_camera.h"
#include "ui/camera_files.h"
#include "ui/camera_gamepad.h"
#include "ui/camera_path_editor.h"
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace remix::ui {
  // A camera of its own in world space, which the user flies through the scene
  // (docs/features/free-camera.md). It starts where the game's camera is and
  // does not follow it afterwards. Input is read once per UI frame and applied
  // once per rendered frame, both on the thread that presents.
  class FreeCamera {
  public:
    static constexpr float kMaxBlendBackSeconds = 3;
    static constexpr float kMaxGlideSeconds = 60;

    // One UI frame's input (ui/free_camera_input.cpp fills it from ImGui).
    struct Input {
      // The settings panel is open. The camera window does not count.
      bool menuOpen = false;
      bool inForeground = true;
      // A wait screen covers the game.
      bool paused = false;
      // The UI uses the keyboard for text, and the mouse.
      bool wantsText = false, wantsMouse = false;
      // By virtual key (runtime/key_binding.h): held, and pressed since the
      // last frame. Shift, Ctrl and Alt under their keys for either side.
      std::array<bool, 256> held{}, pressed{};
      double mouseRight = 0, mouseDown = 0, wheel = 0;
      // The game's input can be held back (RemixSdlWindow::canHoldGameInput).
      bool canHoldGameInput = true;
    };

    // The settings the camera reads: the active profile's, wherever it is used.
    explicit FreeCamera(const config::Settings &settings) : m_settings(settings) {}
    // Where a relative folder for its files starts: the executable's folder.
    // The executable's folder, and the profiles' (CameraFiles).
    void setFolders(std::filesystem::path base, std::filesystem::path data) {
      m_baseFolder = std::move(base);
      m_dataFolder = std::move(data);
    }

    // A new session starts with the camera off and its window closed.
    void reset();

    void readInput(const Input &input);
    // Whether a text field has to let go of the keyboard, once.
    bool takeKeyboardRelease() { return std::exchange(m_releasesKeyboard, false); }

    // The time since the last call: a rendered frame.
    double takeFrameSeconds();
    // Whether the host has set its camera since the last call.
    bool takeViewChange(uint64_t cameraSetups) { return std::exchange(m_cameraSetups, cameraSetups) != cameraSetups; }

    // The cursor is hidden and held, because the mouse turns the camera.
    bool holdsMouse() const { return m_holdsMouse; }
    // The game must not get keyboard and mouse input.
    bool holdsGameInput() const { return m_holdsGameInput; }

    // Advances the camera by one rendered frame and returns its view.
    // isViewed: the game drew a 3D scene since the last frame.
    scene::FreeCameraView update(const scene::free_camera::Matrix4d &gameViewToWorld, bool isLeftHanded,
                                 double gameFieldOfView, double seconds, bool isViewed);
    // Without a game camera to start from (or one without perspective).
    void updateWithoutView();
    // Where the host's coordinates have their origin in the world, before
    // update. The camera keeps its place in the world when that moves.
    void setWorldOrigin(const scene::free_camera::Vector3d &origin);

    bool isActive() const { return m_state != State::Off; }

    // The camera window shows the cursor and keeps the keyboard and mouse from
    // the game, as the panel does. So it is never open while the user plays.
    bool isWindowOpen() const { return m_isWindowOpen; }
    void openWindow();
    void closeWindow();
    // Nothing of Remix may cover the picture.
    bool isInterfaceHidden() const { return m_isInterfaceHidden; }
    void showInterface();

    // The user's state in a sentence, for the window and the panel.
    std::string describeState() const;
    // A short note about the camera, while one is on the screen.
    bool getNote(std::string &text, std::string &subText) const;

    // Drawing (ui/free_camera_window.cpp).
    enum class MenuRequest { None, Show, Hide };
    void drawGuides() const;
    void drawNote() const;
    // Changes settings, and returns what it asks of the settings panel.
    MenuRequest drawWindow(config::Settings &settings, const config::PanelState &panel, bool isMenuOpen);

  private:
    enum class State { Off, Flying, BlendingBack };
    using Vector3d = scene::free_camera::Vector3d;
    using CameraShot = scene::free_camera::CameraShot;

    // What moves the camera at the next rendered frame.
    struct Steering {
      Vector3d move; // held keys, -1 to 1: right, up and forward
      double turnRight = 0, tiltUp = 0, rollRight = 0;
      double speed = 1;
      double zoomIn = 0, speedUp = 0;       // held buttons, -1 to 1
      double mouseRight = 0, mouseDown = 0; // movement since the last rendered frame
    };

    const config::FreeCameraSettings &options() const { return m_settings.freeCamera; }
    void start(const scene::free_camera::Matrix4d &gameViewToWorld);
    void stop();
    void stopMotion();
    void fly(double seconds);
    void jumpTo(const scene::free_camera::Matrix4d &gameViewToWorld);
    bool isZUp() const;
    // Game units a metre.
    double unitsPerMeter() const;
    Vector3d getWorldUp() const;
    double getFieldOfView() const { return m_fieldOfView.value_or(m_gameFieldOfView); }
    double getProjectionScale() const;
    // Zooms. With m_keepsSubjectSize, the camera moves so that the subject keeps its size.
    void setFieldOfView(double fieldOfView);
    void switchControls();
    void hideInterface();
    void addGamepadInput();
    void setNote(const std::string &text, const std::string &subText);
    void showSpeedNote();
    void showControlsNote();
    bool hasStartOffset() const;

    scene::free_camera::WorldInfo getWorldInfo() const;
    // The view with its place in the world, as files and lists hold it.
    CameraShot getShot() const;
    void setShot(const CameraShot &shot);
    // Moves to a place in the world at the next rendered frame, at once or as a glide.
    void goTo(const CameraShot &shot, double glideSeconds);
    // Returns whether the view jumped.
    bool advanceGlide(double seconds);
    CameraPathEditor::Camera getCameraForPath() const;
    CameraFiles files() const { return {m_baseFolder, options().folder, m_dataFolder}; }
    void loadSavedPositions();
    void storeSavedPositions();

    // The window's parts.
    MenuRequest drawHeader(config::FreeCameraSettings &settings, bool isMenuOpen);
    void drawMoveTab(config::FreeCameraSettings &settings, const config::PanelState &panel);
    void drawLensTab();
    void drawViewTab(config::FreeCameraSettings &settings);
    void drawSavedPositions(config::FreeCameraSettings &settings);
    void drawExactNumbers();
    void drawGameInput(config::FreeCameraSettings &settings);
    void drawGamepad(config::FreeCameraSettings &settings);
    void drawKeySettings(config::FreeCameraSettings &settings, const config::PanelState &panel);

    const config::Settings &m_settings;
    std::filesystem::path m_baseFolder = ".", m_dataFolder = ".";

    State m_state = State::Off;
    scene::free_camera::CameraPose m_pose;
    scene::free_camera::ViewConvention m_convention;
    // The game camera's up direction when the free camera started.
    Vector3d m_startUp{0, 0, 1};
    scene::free_camera::TrackedMovement m_gameMovement;
    bool m_wasLevel = true;
    bool m_jumpToGameCamera = false;

    Steering m_steering;
    CameraGamepad m_gamepad;
    scene::free_camera::SmoothedSpeed m_moveRight, m_moveUp, m_moveForward;
    scene::free_camera::SmoothedTurn m_turnRight, m_tiltUp, m_rollRight;
    double m_speedFactor = 1; // the mouse wheel's change to the movement speed

    bool m_playsGame = false; // the user gave the keyboard and mouse to the game
    uint32_t m_framesWithoutView = 0;
    bool m_holdsMouse = false, m_holdsGameInput = false;
    bool m_isLooking = false; // the mouse turns the camera until its right button is released
    bool m_canHoldGameInput = true;
    bool m_releasesKeyboard = false;

    bool m_isWindowOpen = false;
    bool m_reopensWindow = false; // closed because the user plays the game
    bool m_isInterfaceHidden = false;
    bool m_reopensAfterHiding = false;
    double m_typedNumber = 0; // applies once its field is left

    // The blend back to the game's camera.
    scene::free_camera::CameraPose m_blendStart;
    double m_blendStartFieldOfView = 0, m_blendSeconds = 0, m_blendTime = 0;

    std::chrono::steady_clock::time_point m_lastFrame;
    uint64_t m_cameraSetups = 0;
    double m_lastStepSeconds = 0;
    Vector3d m_worldOrigin;

    // A glide to another place. The places are in the world.
    struct Glide {
      CameraShot start, end;
      double seconds = 0, time = 0;
    };
    std::optional<Glide> m_glide;
    CameraPathEditor m_pathEditor;

    std::vector<scene::free_camera::SavedPosition> m_savedPositions;
    bool m_hasLoadedPositions = false;
    // The last position that the user deleted, and its place in the list.
    std::optional<std::pair<size_t, scene::free_camera::SavedPosition>> m_deletedPosition;
    std::string m_newPositionName, m_positionsProblem;

    // Without a field of view of its own, the camera uses the game's.
    std::optional<double> m_fieldOfView;
    double m_gameFieldOfView = 1;
    bool m_keepsSubjectSize = false;
    float m_subjectMeters = 3;

    std::string m_note, m_noteDetail;
    std::chrono::steady_clock::time_point m_noteEnd;
  };
} // namespace remix::ui
