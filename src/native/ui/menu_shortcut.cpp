#include "ui/menu_shortcut.h"
#if REMIX_HAS_USD
#include "usd/capture.h"
#endif

namespace remix::ui {
  bool menuShortcut(RemixSdlWindow &window, config::Profiles &profiles, ProfileUi &ui, bool panelOpen) {
    auto panel = profiles.panel();
    remixapi_Key key{};
    uint32_t modifiers = 0;
    if (window.takeCapturedMenuShortcut(key, modifiers)) {
      panel.menuKey = key;
      panel.menuModifiers = modifiers;
      profiles.savePanel(panel);
    }
    if (window.takeCapturedSceneCaptureShortcut(key, modifiers)) {
      panel.sceneCaptureKey = key;
      panel.sceneCaptureModifiers = modifiers;
      profiles.savePanel(panel);
    }
    if (ui.captureMenuShortcut && panelOpen)
      window.captureMenuShortcut();
    else if (ui.captureSceneCaptureShortcut && panelOpen)
      window.captureSceneCaptureShortcut();
    else if (!panelOpen)
      window.cancelMenuShortcutCapture(); // No key is taken while the panel is closed.
    ui.captureMenuShortcut = ui.captureSceneCaptureShortcut = false;
    window.setMenuShortcut(static_cast<remixapi_Key>(panel.menuKey), panel.menuModifiers);
    window.setSceneCaptureShortcut(static_cast<remixapi_Key>(panel.sceneCaptureKey), panel.sceneCaptureModifiers);
    ui.capturingMenuShortcut = window.capturingMenuShortcut();
    ui.capturingSceneCaptureShortcut = window.capturingSceneCaptureShortcut();
    ui.menuShortcut = RemixSdlWindow::shortcutName(static_cast<remixapi_Key>(panel.menuKey), panel.menuModifiers);
    ui.sceneCaptureShortcut = panel.sceneCaptureKey
                                  ? RemixSdlWindow::shortcutName(static_cast<remixapi_Key>(panel.sceneCaptureKey),
                                                                 panel.sceneCaptureModifiers)
                                  : std::string();
    // Pressed with the panel open or closed alike.
    if (window.takeSceneCapturePress()) {
#if REMIX_HAS_USD
      usd::requestCapture();
#endif
    }
    return window.takeMenuToggle();
  }

  bool screenshotShortcut(RemixSdlWindow &window, config::Profiles &profiles, ProfileUi &ui, bool panelOpen) {
    auto panel = profiles.panel();
    remixapi_Key key{};
    uint32_t modifiers = 0;
    if (window.takeCapturedScreenshotShortcut(key, modifiers)) {
      panel.screenshotKey = key;
      panel.screenshotModifiers = modifiers;
      profiles.savePanel(panel);
    }
    if (ui.captureScreenshotShortcut && panelOpen)
      window.captureScreenshotShortcut();
    else if (!panelOpen)
      window.cancelScreenshotShortcutCapture();
    ui.captureScreenshotShortcut = false;
    window.setScreenshotShortcut(static_cast<remixapi_Key>(panel.screenshotKey), panel.screenshotModifiers);
    ui.capturingScreenshotShortcut = window.capturingScreenshotShortcut();
    ui.screenshotShortcut =
        RemixSdlWindow::shortcutName(static_cast<remixapi_Key>(panel.screenshotKey), panel.screenshotModifiers);
    return window.takeScreenshotPresses() != 0;
  }

  bool hudShortcut(RemixSdlWindow &window, config::Profiles &profiles, ProfileUi &ui, bool panelOpen) {
    auto panel = profiles.panel();
    remixapi_Key key{};
    uint32_t modifiers = 0;
    if (window.takeCapturedHudShortcut(key, modifiers)) {
      panel.hudKey = key;
      panel.hudModifiers = modifiers;
      profiles.savePanel(panel);
    }
    if (ui.captureHudShortcut && panelOpen)
      window.captureHudShortcut();
    else if (!panelOpen)
      window.cancelHudShortcutCapture();
    ui.captureHudShortcut = false;
    window.setHudShortcut(static_cast<remixapi_Key>(panel.hudKey), panel.hudModifiers);
    ui.capturingHudShortcut = window.capturingHudShortcut();
    ui.hudShortcut = RemixSdlWindow::shortcutName(static_cast<remixapi_Key>(panel.hudKey), panel.hudModifiers);
    return window.takeHudToggle();
  }
} // namespace remix::ui
