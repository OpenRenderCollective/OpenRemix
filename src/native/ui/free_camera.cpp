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
#include "ui/free_camera.h"
#include "ui/join.h"
#include <algorithm>
#include <cmath>

namespace remix::ui {
  using namespace scene::free_camera;
  using config::describeKeys;
  namespace vk = config::vk;

  namespace {
    // A longer frame, such as a loading hitch, moves the camera no further than this.
    constexpr double kMaxStepSeconds = 0.1;
    constexpr double kFastFactor = 4.0;
    constexpr double kSlowFactor = 0.25;
    constexpr double kWheelFactor = 1.2;
    // How many times as fast or as long the speed and the lens get in a second with a held gamepad button.
    constexpr double kSpeedRate = 2.5;
    constexpr double kZoomRate = 1.6;
    constexpr double kMinSpeedFactor = 0.001;
    constexpr double kMaxSpeedFactor = 1000.0;
    constexpr const char *kSavedPositionsFile = "Saved Positions.txt";
    constexpr std::chrono::milliseconds kNoteDuration{2500};
    // After this many menu frames without a rendered view, the game shows a menu or a loading screen.
    constexpr uint32_t kMaxFramesWithoutView = 10;

  } // namespace

  bool FreeCamera::hasStartOffset() const {
    const auto &o = options();
    return o.startPosition != std::array<float, 3>{} || o.startYaw != 0 || o.startPitch != 0;
  }

  bool FreeCamera::isZUp() const {
    using WorldUp = config::FreeCameraSettings::WorldUp;
    return options().worldUp == WorldUp::GameSettings ? m_settings.zUp : options().worldUp == WorldUp::Z;
  }

  double FreeCamera::unitsPerMeter() const { return 1.0 / std::max(double(m_settings.trace.sceneScale), 1e-6); }

  namespace {
    // Every key held; for a press, also one of them pressed since the last frame.
    bool holds(const FreeCamera::Input &input, const config::KeyCombination &keys) {
      return !keys.empty() &&
             std::all_of(keys.begin(), keys.end(), [&](uint8_t key) { return input.held[key] || input.pressed[key]; });
    }
    bool presses(const FreeCamera::Input &input, const config::KeyCombination &keys) {
      return holds(input, keys) &&
             std::any_of(keys.begin(), keys.end(), [&](uint8_t key) { return input.pressed[key]; });
    }
  } // namespace

  void FreeCamera::readInput(const Input &input) {
    const auto &o = options();
    m_canHoldGameInput = input.canHoldGameInput;
    // The window opens and closes in every state, also from a text field.
    if (input.inForeground && presses(input, o.keyToggleWindow)) {
      if (m_isWindowOpen)
        closeWindow();
      else
        openWindow();
    }

    // The game gets its input back while it draws no scene, so its own menus stay usable.
    const bool isViewed = m_framesWithoutView < kMaxFramesWithoutView;
    m_framesWithoutView += isViewed ? 1 : 0;
    const bool available = m_state == State::Flying && o.enabled && !o.locked && isViewed && !input.paused;

    // A combination with Ctrl or Alt belongs to the menu.
    const bool keysAvailable =
        available && input.inForeground && !input.wantsText && !input.held[vk::Control] && !input.held[vk::Menu];
    const bool mouseOverMenu = (input.menuOpen || m_isWindowOpen) && !m_isLooking && input.wantsMouse;

    if (keysAvailable && !mouseOverMenu && presses(input, o.keySwitchControls))
      switchControls();

    const bool controlsCamera = available && !m_playsGame;
    const bool showsCursor = input.menuOpen || m_isWindowOpen;

    // While the cursor is shown, the right mouse button turns the camera from where it is pressed until its release.
    if (!controlsCamera || !input.inForeground || !showsCursor || !input.held[vk::RButton]) {
      m_isLooking = false;
    } else if (!mouseOverMenu && input.pressed[vk::RButton]) {
      m_isLooking = true;
      m_releasesKeyboard = true; // A text field stops taking the keys.
    }
    m_holdsMouse = controlsCamera && input.inForeground && (!showsCursor || m_isLooking);
    // The panel alone holds back only what it uses itself.
    m_holdsGameInput = controlsCamera && o.holdGameInput && (m_isWindowOpen || !input.menuOpen);

    if (!controlsCamera || !input.inForeground) {
      m_steering = {};
      return;
    }

    // Held keys replace the last state.
    const auto held = [&](const config::KeyCombination &keys) {
      return keysAvailable && holds(input, keys) ? 1.0 : 0.0;
    };
    const auto pressed = [&](const config::KeyCombination &keys) { return keysAvailable && presses(input, keys); };
    const double tiltSign = o.invertY ? -1.0 : 1.0;
    m_steering.move.x = held(o.keyMoveRight) - held(o.keyMoveLeft);
    m_steering.move.y = held(o.keyMoveUp) - held(o.keyMoveDown);
    m_steering.move.z = held(o.keyMoveForward) - held(o.keyMoveBack);
    m_steering.turnRight = held(o.keyYawRight) - held(o.keyYawLeft);
    // The default keys place "pitch down" above "pitch up", as on a flight stick, so it raises the view.
    m_steering.tiltUp = tiltSign * (held(o.keyPitchDown) - held(o.keyPitchUp));
    m_steering.rollRight = held(o.keyRollRight) - held(o.keyRollLeft);
    m_steering.zoomIn = m_steering.speedUp = 0;
    m_steering.speed =
        (held(o.keyMoveFaster) > 0 ? kFastFactor : 1.0) * (held(o.keyMoveSlower) > 0 ? kSlowFactor : 1.0);

    if (o.useGamepad)
      addGamepadInput();

    if (pressed(o.keyJumpToGameCamera))
      m_jumpToGameCamera = true;
    if (pressed(o.keyLevelHorizon))
      levelHorizon(m_pose, getWorldUp(), m_convention);
    if (pressed(o.keyHideInterface)) {
      if (m_isInterfaceHidden)
        showInterface();
      else
        hideInterface();
    }
    if (pressed(o.keyPlayPath)) {
      if (m_pathEditor.isEmpty())
        setNote("The camera path has no keys yet", join("Press ", describeKeys(o.keyAddPathKey), " to add one."));
      m_pathEditor.togglePlay(getCameraForPath());
    }
    if (pressed(o.keyAddPathKey))
      setNote(m_pathEditor.addKey(getCameraForPath(), o.secondsBetweenKeys), "");
    if (pressed(o.keyRecordPath)) {
      m_pathEditor.toggleRecording(getCameraForPath());
      if (!m_pathEditor.isRecording())
        setNote("Your movement is now a camera path", join("Press ", describeKeys(o.keyPlayPath), " to play it."));
    }

    // Mouse movement adds up, so none is lost when UI frames and rendered frames do not alternate.
    if (m_holdsMouse) {
      m_steering.mouseRight += input.mouseRight;
      m_steering.mouseDown += tiltSign * input.mouseDown;
    }

    if (input.wheel != 0 && !mouseOverMenu) {
      m_speedFactor = std::clamp(m_speedFactor * std::pow(kWheelFactor, input.wheel), kMinSpeedFactor, kMaxSpeedFactor);
      showSpeedNote();
    }
  }

  void FreeCamera::showSpeedNote() { setNote(join("Speed x ", std::round(m_speedFactor * 100.0) / 100.0), ""); }

  void FreeCamera::addGamepadInput() {
    const CameraGamepad::State pad = m_gamepad.read();
    const double tiltSign = options().invertY ? -1.0 : 1.0;
    const auto add = [](double &value, double amount) { value = std::clamp(value + amount, -1.0, 1.0); };
    add(m_steering.move.x, pad.leftStick.x);
    add(m_steering.move.y, pad.rightTrigger - pad.leftTrigger);
    add(m_steering.move.z, pad.leftStick.y);
    // As with the mouse, a zoomed view turns slower.
    const double turnScale = 1.0 / std::max(getProjectionScale(), 1.0);
    add(m_steering.turnRight, turnScale * pad.rightStick.x);
    add(m_steering.tiltUp, turnScale * tiltSign * pad.rightStick.y);
    add(m_steering.rollRight, pad.shoulders);
    m_steering.zoomIn = pad.dpadX;
    m_steering.speedUp = pad.dpadY;
  }

  void FreeCamera::switchControls() {
    m_playsGame = !m_playsGame;
    if (m_playsGame) {
      // The window would keep the cursor and the game's input.
      m_reopensWindow = m_isWindowOpen;
      m_isWindowOpen = false;
    } else if (m_reopensWindow) {
      openWindow();
    }
    showControlsNote();
  }

  void FreeCamera::hideInterface() {
    setNote("Remix is hidden", join("Press ", describeKeys(options().keyHideInterface), " to bring it back."));
    m_isInterfaceHidden = true;
    m_reopensAfterHiding = m_isWindowOpen;
    m_isWindowOpen = false;
  }

  void FreeCamera::showInterface() {
    m_isInterfaceHidden = false;
    if (m_reopensAfterHiding && m_playsGame) {
      m_reopensWindow = true;
    } else if (m_reopensAfterHiding) {
      openWindow();
    }
    m_reopensAfterHiding = false;
  }

  void FreeCamera::openWindow() {
    m_isInterfaceHidden = false;
    m_reopensAfterHiding = false;
    m_isWindowOpen = true;
    m_playsGame = false;
    m_reopensWindow = false;
  }

  void FreeCamera::closeWindow() {
    m_isWindowOpen = false;
    m_reopensWindow = false;
    if (m_state == State::Flying && !options().locked) {
      showControlsNote();
    }
  }

  void FreeCamera::showControlsNote() {
    if (m_playsGame) {
      setNote("You are playing the game", join("The camera stays where it is. Press ",
                                               describeKeys(options().keySwitchControls), " to move the camera."));
    } else {
      setNote("You are moving the camera",
              join("Press ", describeKeys(options().keySwitchControls), " to play the game, or ",
                   describeKeys(options().keyToggleWindow), " to open or close the camera window.",
                   options().holdGameInput && m_canHoldGameInput ? "" : "\nThe game also gets your keys and mouse."));
    }
  }

  void FreeCamera::setNote(const std::string &text, const std::string &subText) {
    if (m_isInterfaceHidden) {
      return;
    }
    m_note = text;
    m_noteDetail = subText;
    m_noteEnd = std::chrono::steady_clock::now() + kNoteDuration;
  }

  bool FreeCamera::getNote(std::string &text, std::string &subText) const {
    if (m_state == State::Off) {
      return false;
    }
    if (m_pathEditor.isRecording() && !m_isInterfaceHidden) {
      text = join("Recording your movement: ", static_cast<int>(m_pathEditor.getRecordedSeconds()), " seconds");
      subText = join("Press ", describeKeys(options().keyRecordPath), " to stop.");
      return true;
    }
    if (std::chrono::steady_clock::now() >= m_noteEnd) {
      return false;
    }
    text = m_note;
    subText = m_noteDetail;
    return true;
  }

  Vector3d FreeCamera::getWorldUp() const { return worldUpFor(isZUp(), m_startUp); }

  double FreeCamera::getProjectionScale() const {
    // A projection without perspective has no field of view to change.
    return m_fieldOfView.has_value() && m_gameFieldOfView > 1e-3 ? projectionScaleFor(m_gameFieldOfView, *m_fieldOfView)
                                                                 : 1.0;
  }

  void FreeCamera::setFieldOfView(double fieldOfView) {
    const double from = getFieldOfView();
    const double to = std::clamp(fieldOfView, kMinFieldOfView, kMaxFieldOfView);
    if (m_keepsSubjectSize) {
      const double distance = sameSizeDistance(m_subjectMeters, from, to);
      m_pose.position += ((m_subjectMeters - distance) * unitsPerMeter()) * axesOf(m_pose, m_convention).forward;
      m_subjectMeters = static_cast<float>(distance);
    }
    m_fieldOfView = to;
  }

  void FreeCamera::stopMotion() {
    m_steering = {};
    m_moveRight = {};
    m_moveUp = {};
    m_moveForward = {};
    m_turnRight = {};
    m_tiltUp = {};
    m_rollRight = {};
  }

  WorldInfo FreeCamera::getWorldInfo() const { return WorldInfo{isZUp(), m_convention.mirror, 0.01 * unitsPerMeter()}; }

  CameraShot FreeCamera::getShot() const {
    CameraShot shot{m_pose, CameraLens{getFieldOfView()}};
    shot.pose.position += m_worldOrigin;
    return shot;
  }

  void FreeCamera::setShot(const CameraShot &shot) {
    m_pose = shot.pose;
    m_pose.position -= m_worldOrigin;
    // Files keep a focus for other renderers; this one has no lens blur.
    m_fieldOfView = std::clamp(shot.lens.fieldOfView, kMinFieldOfView, kMaxFieldOfView);
  }

  CameraPathEditor::Camera FreeCamera::getCameraForPath() const {
    return CameraPathEditor::Camera{getShot(),      getWorldUp(),    m_convention,
                                    getWorldInfo(), unitsPerMeter(), m_state == State::Flying};
  }

  void FreeCamera::goTo(const CameraShot &shot, double glideSeconds) {
    stopMotion();
    m_pathEditor.stop(getCameraForPath());
    m_glide = Glide{getShot(), shot, glideSeconds, 0.0};
  }

  bool FreeCamera::advanceGlide(double seconds) {
    const bool isJump = m_glide->seconds <= 0.0;
    if (!isJump && dot(m_steering.move, m_steering.move) > 0.0) {
      // The user takes over.
      m_glide.reset();
      return false;
    }
    m_glide->time += seconds;
    const double part = isJump ? 1.0 : std::min(m_glide->time / m_glide->seconds, 1.0);
    setShot(blendShot(m_glide->start, m_glide->end, easeInOut(part)));
    if (part >= 1.0) {
      m_glide.reset();
    }
    // The mouse does not turn the view afterwards.
    stopMotion();
    return isJump;
  }

  void FreeCamera::loadSavedPositions() {
    m_hasLoadedPositions = true;
    m_positionsProblem.clear();
    std::string text;
    if (!files().exists(kSavedPositionsFile)) {
      return;
    }
    WorldInfo world;
    m_positionsProblem = files().read(kSavedPositionsFile, text) ? readSavedPositions(text, m_savedPositions, world)
                                                                 : "The file cannot be opened.";
    if (!m_positionsProblem.empty()) {
      m_positionsProblem = join("The saved positions in ", files().folderName(), "/", kSavedPositionsFile,
                                " could not be read. ", m_positionsProblem, " Saving a position replaces the file.");
    }
  }

  void FreeCamera::storeSavedPositions() {
    m_positionsProblem.clear();
    if (!files().write(kSavedPositionsFile, writeSavedPositions(m_savedPositions, getWorldInfo()))) {
      m_positionsProblem =
          join("The positions could not be written to ", files().folderName(), ". They last until the game closes.");
    }
  }

  void FreeCamera::jumpTo(const Matrix4d &gameViewToWorld) {
    m_pose = poseFromViewToWorld(gameViewToWorld, m_convention);
    m_startUp = gameViewToWorld[1].xyz();
    levelHorizon(m_pose, getWorldUp(), m_convention);
    stopMotion();
  }

  void FreeCamera::start(const Matrix4d &gameViewToWorld) {
    m_state = State::Flying;
    jumpTo(gameViewToWorld);
    m_jumpToGameCamera = false;
    m_glide.reset();
    m_playsGame = false;
    m_reopensWindow = false;
    m_speedFactor = 1.0;
    m_fieldOfView.reset();
    m_keepsSubjectSize = false;
    if (!options().locked) {
      showControlsNote();
    }
  }

  void FreeCamera::stop() {
    m_pathEditor.stop(getCameraForPath());
    m_state = State::Off;
    m_holdsMouse = false;
    m_isLooking = false;
    m_holdsGameInput = false;
    m_reopensWindow = false;
    m_isInterfaceHidden = false;
    m_reopensAfterHiding = false;
    m_glide.reset();
    stopMotion();
  }

  void FreeCamera::reset() {
    stop();
    m_isWindowOpen = m_playsGame = false;
  }

  void FreeCamera::fly(double seconds) {
    if (options().keepHorizonLevel && !m_wasLevel) {
      levelHorizon(m_pose, getWorldUp(), m_convention);
    }
    m_wasLevel = options().keepHorizonLevel;

    if (options().locked) {
      stopMotion();
      return;
    }

    if (m_steering.speedUp != 0.0) {
      m_speedFactor = std::clamp(m_speedFactor * std::pow(kSpeedRate, m_steering.speedUp * seconds), kMinSpeedFactor,
                                 kMaxSpeedFactor);
      showSpeedNote();
    }
    if (m_steering.zoomIn != 0.0) {
      setFieldOfView(fieldOfViewOf(focalLengthOf(getFieldOfView()) * std::pow(kZoomRate, m_steering.zoomIn * seconds)));
    }

    const double speed = 0.01 * unitsPerMeter() * options().speed * m_speedFactor * m_steering.speed;
    const double keyTurnSpeed = kPi * options().turningSpeed;
    // A zoomed view turns slower, so the picture moves at about the same speed.
    const double mouseTurn = options().mouseSensitivity * kDegreesToRadians / std::max(getProjectionScale(), 1.0);
    const double moveSmoothing = options().movementSmoothing;
    const double lookSmoothing = options().turnSmoothing;

    CameraMotion motion;
    motion.moveRight = m_moveRight.advance(m_steering.move.x * speed, seconds, moveSmoothing);
    motion.moveUp = m_moveUp.advance(m_steering.move.y * speed, seconds, moveSmoothing);
    motion.moveForward = m_moveForward.advance(m_steering.move.z * speed, seconds, moveSmoothing);
    motion.turnRight = m_turnRight.advance(m_steering.mouseRight * mouseTurn, m_steering.turnRight * keyTurnSpeed,
                                           seconds, lookSmoothing);
    motion.tiltUp =
        m_tiltUp.advance(-m_steering.mouseDown * mouseTurn, m_steering.tiltUp * keyTurnSpeed, seconds, lookSmoothing);
    motion.rollRight = m_rollRight.advance(0.0, 0.5 * m_steering.rollRight * keyTurnSpeed, seconds, lookSmoothing);

    // Without a new menu frame there is no new input.
    m_steering = {};

    const MoveRules rules{options().keepHorizonLevel, options().moveForwardLevel};
    moveCamera(m_pose, motion, rules, getWorldUp(), m_convention);
  }

  scene::FreeCameraView FreeCamera::update(const Matrix4d &gameViewToWorld, bool isLeftHanded, double gameFieldOfView,
                                           double frameSeconds, bool isViewed) {
    if (isViewed) {
      m_framesWithoutView = 0;
    }

    scene::FreeCameraView view;
    const bool enabled = options().enabled;
    if (!enabled && m_state == State::Off) {
      return view;
    }

    const double seconds = std::clamp(frameSeconds, 0.0, kMaxStepSeconds);
    // A recording takes the view that the last frame showed.
    if (enabled && m_state == State::Flying) {
      m_pathEditor.record(m_lastStepSeconds, getCameraForPath());
    }
    m_lastStepSeconds = seconds;

    const Vector3d gamePosition = gameViewToWorld[3].xyz();
    // The convention follows the game's matrix in every frame, so the free view always fits the projection.
    m_convention = readConvention(gameViewToWorld, isLeftHanded);
    m_gameFieldOfView = gameFieldOfView;

    if (enabled && m_state == State::Off) {
      start(gameViewToWorld);
      if (hasStartOffset()) {
        const auto &p = options().startPosition;
        applyStartOffset(m_pose, Vector3d{p[0], p[1], p[2]}, options().startYaw, options().startPitch, getWorldUp(),
                         m_convention);
        view.cut = true;
      }
    } else if (enabled && m_state == State::BlendingBack) {
      // The camera flies on from where the blend is.
      m_state = State::Flying;
      m_wasLevel = false;
    } else if (!enabled && m_state == State::Flying) {
      if (options().blendBackSeconds <= 0) {
        stop();
        view.cut = true;
        return view;
      }
      m_state = State::BlendingBack;
      m_glide.reset();
      m_pathEditor.stop(getCameraForPath());
      m_blendStart = m_pose;
      m_blendStartFieldOfView = getFieldOfView();
      m_blendSeconds = std::min(double(options().blendBackSeconds), double(kMaxBlendBackSeconds));
      m_blendTime = 0;
      stopMotion();
      m_holdsMouse = m_holdsGameInput = m_isLooking = false;
    } else if (options().followGameCamera && m_state == State::Flying) {
      m_pose.position += m_gameMovement.movedTo(gamePosition);
    }
    m_gameMovement.lastPosition = gamePosition;

    if (m_state == State::BlendingBack) {
      if (m_blendTime >= m_blendSeconds) {
        // The last frame already showed the game's view.
        stop();
        return view;
      }
      m_blendTime += seconds;
      const double part = easeInOut(m_blendTime / m_blendSeconds);
      m_pose = blendPose(m_blendStart, poseFromViewToWorld(gameViewToWorld, m_convention), part);
      if (m_fieldOfView.has_value()) {
        m_fieldOfView = m_blendStartFieldOfView + part * (m_gameFieldOfView - m_blendStartFieldOfView);
      }
    } else {
      if (m_jumpToGameCamera) {
        // A recording ends at the place before the jump.
        m_pathEditor.stop(getCameraForPath());
        jumpTo(gameViewToWorld);
        m_glide.reset();
        view.cut = true;
      }
      if (m_glide.has_value()) {
        view.cut |= advanceGlide(seconds);
      } else if (const auto step = m_pathEditor.advance(seconds, getCameraForPath())) {
        setShot(step->shot);
        view.cut |= step->cut;
        // The keys and the mouse do not disturb the path.
        stopMotion();
      } else {
        fly(seconds);
      }
    }
    m_jumpToGameCamera = false;

    view.active = true;
    view.viewToWorld = viewToWorldFromPose(m_pose, m_convention);
    view.projectionScale = getProjectionScale();
    view.hideViewModel = options().hideViewModel;
    return view;
  }

  double FreeCamera::takeFrameSeconds() {
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now - std::exchange(m_lastFrame, now)).count();
  }

  void FreeCamera::updateWithoutView() {
    if (!options().enabled && m_state != State::Off)
      stop();
  }

  void FreeCamera::setWorldOrigin(const Vector3d &origin) {
    const Vector3d shift = m_worldOrigin - origin;
    m_worldOrigin = origin;
    m_pose.position += shift;
    m_blendStart.position += shift;
    m_gameMovement.lastPosition += shift;
  }
} // namespace remix::ui
