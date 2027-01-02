#pragma once
#include "runtime/profiles.h"

namespace remix::ui {
  enum class ProfileAction { None, Load, New, Revert };
  enum class UnsavedChoice { Save, Discard, Cancel };
  // Shared by the modal UI and CPU tests; failed actions leave the dialog open.
  struct ProfileActions {
    ProfileAction pending = ProfileAction::None;
    std::string name;
    bool request(config::Profiles &profiles, ProfileAction action, const std::string &target = {});
    bool resolve(config::Profiles &profiles, UnsavedChoice choice);

  private:
    bool execute(config::Profiles &profiles);
  };
  struct ProfileUi {
    ProfileActions actions;
    std::string selected;
    char name[256]{};
    bool nameDialog = false, duplicate = false, focusName = false;
    bool restoreTab = true;
    // The panel's property search (empty: the tabs show).
    char search[128]{};
    // The panel's shortcut (ui/menu_shortcut.cpp): its name, whether the next key
    // pressed becomes it, and the header button's request for that.
#if defined(__APPLE__)
    std::string menuShortcut = "Cmd+X";
#else
    std::string menuShortcut = "Alt+X";
#endif
    bool capturingMenuShortcut = false, captureMenuShortcut = false;
    // The USD scene capture shortcut, likewise ("" while none is set).
    std::string sceneCaptureShortcut;
    bool capturingSceneCaptureShortcut = false, captureSceneCaptureShortcut = false;
    // The screenshot shortcut, the same way (ui::screenshotShortcut).
#if defined(__APPLE__)
    std::string screenshotShortcut = "Cmd+F12";
#else
    std::string screenshotShortcut = "Alt+F12";
#endif
    bool capturingScreenshotShortcut = false, captureScreenshotShortcut = false;
    // The performance overlay's shortcut, the same way (ui::hudShortcut).
    std::string hudShortcut = "Alt+H";
    bool capturingHudShortcut = false, captureHudShortcut = false;
  };
  void drawProfiles(config::Profiles &profiles, ProfileUi &ui);
  void drawProfileFooter(config::Profiles &profiles, ProfileUi &ui);
  void drawMods(ProfileUi &ui, config::Settings &settings);
  void drawProfileDialogs(config::Profiles &profiles, ProfileUi &ui);
  // The panel's tabs, as config::PanelState::tab counts them: the order they are shown in, but
  // for Plugin (a plugin's own, where one draws: remixapi_imgui_RegisterDrawCallback), which is
  // shown first. drawPanel draws Profiles and Plugin itself and the others through
  // DrawSettingsTab; the tabs up to Capture edit the profile's settings.
  enum class Tab {
    Display,
    Lighting,
    Materials,
    Sky,
    PostProcess,
    Performance,
    Diagnostics,
    Textures,
    Capture,
    Profiles,
    Plugin
  };
  using DrawSettingsTab = void (*)(void *, int, config::Settings &);
  bool drawPanel(config::Profiles &profiles, ProfileUi &ui, void *user, DrawSettingsTab drawTab);
  void toolkitStyle();
  void toolkitColors();
  // Adds Inter, the panel's font (ui/font.cpp), to a new context's atlas.
  void toolkitFont();
} // namespace remix::ui
