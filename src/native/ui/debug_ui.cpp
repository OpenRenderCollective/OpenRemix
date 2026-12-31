#include <cstdio>
#include "runtime/runtime.h"
#include "ui/theme.h"
#if REMIX_HAS_USD
#include "usd/mods.h"
#endif
#include "ui/context.h"
#include "ui/bake_progress.h"
#include "ui/free_camera_overlay.h"
#include "api/imgui_compat.h"
#include <algorithm>
#include <cmath>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

namespace remix {
  // XR's frame target (runtime/xr_target.cpp) is larger than the window, which
  // shows it fitted: the UI is laid out in that fitted rectangle (its size in
  // the window's points) and drawn over the whole target, so it is the size it
  // would be in the window; the mouse's window positions are moved into it.
  void RemixNativeRuntime::fitUiToXrTarget() {
    if (m_windowImages.empty() || !m_swapchainExtent.width || !m_swapchainExtent.height)
      return;
    auto &io = ImGui::GetIO();
    const ImVec2 points = io.DisplaySize, scale = io.DisplayFramebufferScale;
    if (points.x <= 0 || points.y <= 0 || scale.x <= 0 || scale.y <= 0)
      return;
    const float targetW = float(m_swapchainExtent.width), targetH = float(m_swapchainExtent.height);
    const float windowW = points.x * scale.x, windowH = points.y * scale.y; // pixels
    const float fit = std::min(windowW / targetW, windowH / targetH);
    const ImVec2 size(targetW * fit / scale.x, targetH * fit / scale.y);
    const ImVec2 offset((windowW - targetW * fit) * .5f / scale.x, (windowH - targetH * fit) * .5f / scale.y);
    io.DisplaySize = size;
    io.DisplayFramebufferScale = ImVec2(targetW / size.x, targetH / size.y);
    // This frame's mouse positions (those queued since the last NewFrame; the
    // ones it left for this frame were moved then).
    auto &queue = ImGui::GetCurrentContext()->InputEventsQueue;
    for (int i = std::min(m_uiEventsAdjusted, queue.Size); i < queue.Size; ++i)
      if (queue[i].Type == ImGuiInputEventType_MousePos && queue[i].MousePos.PosX != -FLT_MAX) {
        queue[i].MousePos.PosX -= offset.x;
        queue[i].MousePos.PosY -= offset.y;
      }
  }

  void RemixNativeRuntime::drawUi(VkCommandBuffer commandBuffer) {
    if (!m_gui)
      return;
    ui::UiScope scope(m_gui);
    // Asynchronous presentation: Present built this frame's UI on its thread
    // (commandBuffer null); the render thread records it only if it did.
    if (commandBuffer && m_asyncActive && !m_uiFrameBuilt)
      return;
    if (!commandBuffer)
      m_uiFrameBuilt = false;
    // The bootstrap UI pipeline is prepared by the same worker. Surface
    // presentation and SDL input remain available while its first job runs.
    if (!ui::prepareVulkanPipeline(commandBuffer == VK_NULL_HANDLE))
      return;
    if (commandBuffer) {
      ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), commandBuffer);
      return;
    }
    ImGui_ImplVulkan_NewFrame();
    applyUiEvents();
    ImGui_ImplSDL3_NewFrame();
    // A host window usually hides the OS cursor on its thread (games do), so
    // draw ImGui's own while the menu is open and the OS cursor is hidden.
    ImGui::GetIO().MouseDrawCursor = m_window.embedded() &&
                                     (m_uiState != REMIXAPI_UI_STATE_NONE || m_freeCamera.isWindowOpen()) &&
                                     !SDL_CursorVisible();
    ui::theme::setColors(m_profiles.panel().background, m_profiles.panel().accent);
    fitUiToXrTarget();
    ImGui::NewFrame();
    m_uiEventsAdjusted = ImGui::GetCurrentContext()->InputEventsQueue.Size;
    showMenu(ui::readFreeCamera(m_freeCamera, m_window, m_profiles.current(), menuOpen(), m_loading));
    if (preparationPending() || !m_preparationFailure.empty()) {
      const auto stats = m_pipelines->statistics();
      const auto &io = ImGui::GetIO();
      ImGui::SetNextWindowPos(m_loading ? ImVec2(io.DisplaySize.x * .5f, io.DisplaySize.y * .5f) : ImVec2(16, 16),
                              ImGuiCond_Always, m_loading ? ImVec2(.5f, .5f) : ImVec2(0, 0));
      ImGui::SetNextWindowBgAlpha(.94f);
      ImGui::Begin("Renderer preparation", nullptr,
                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoSavedSettings);
      ImGui::TextUnformatted(m_loading ? "Preparing renderer" : "Preparing requested settings");
      // The compiles so far as a bar; the scene variants prewarmed in the
      // background keep it going after activation.
      char progress[48];
      std::snprintf(progress, sizeof(progress), "%llu / %llu", (unsigned long long)stats.completed,
                    (unsigned long long)stats.requested);
      ImGui::TextUnformatted("Compiling shaders");
      ImGui::ProgressBar(stats.requested ? float(double(stats.completed) / double(stats.requested)) : 0.f,
                         ImVec2(280, 0), progress);
      if (m_preparation) {
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - m_preparation->started).count();
        ImGui::Text("Elapsed: %.1f s", seconds);
      }
      if (!m_preparationFailure.empty())
        ImGui::TextWrapped("%s", m_preparationFailure.c_str());
      ImGui::Text("%s: settings and diagnostics", m_profileUi.menuShortcut.c_str());
      ImGui::End();
    }
    if (m_backend == config::Backend::ForwardPlus)
      ui::drawBakeProgress(bakingStatistics());
#if REMIX_HAS_USD
    // RTX Remix's corner text: a mod's replacements apply once all are ready.
    if (const auto loading = usd::modLoadText(); !loading.empty()) {
      const auto &io = ImGui::GetIO();
      ImGui::SetNextWindowPos(ImVec2(16, io.DisplaySize.y - 16), ImGuiCond_Always, ImVec2(0, 1));
      ImGui::SetNextWindowBgAlpha(.6f);
      ImGui::Begin("Mod loading", nullptr,
                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
      ImGui::TextUnformatted(loading.c_str());
      ImGui::End();
    }
#endif
    if (m_uiState != REMIXAPI_UI_STATE_NONE) {
      const bool open =
          ui::drawPanel(m_profiles, m_profileUi, this, [](void *user, int tab, config::Settings &settings) {
            static_cast<RemixNativeRuntime *>(user)->drawSettingsTab(tab, settings);
          });
      if (!open)
        setUiState(REMIXAPI_UI_STATE_NONE);
    }
    showMenu(ui::drawFreeCamera(m_freeCamera, m_profiles, menuOpen(), m_screenshot.pending()));
    drawTexturePickerOverlay();
    remixapi_imgui_InvokeOverlayCallback();
    ImGui::Render();
    ui::holdFreeCameraInput(m_freeCamera, m_window, m_profiles.current(), menuOpen());
    for (auto *texture : ImGui::GetPlatformIO().Textures) {
      if (texture->Status != ImTextureStatus_OK)
        ImGui_ImplVulkan_UpdateTexture(texture);
    }
    m_uiFrameBuilt = true;
  }
} // namespace remix
