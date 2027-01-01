// What the performance overlay (ui/hud.h) shows of the Vulkan runtime: figures that the panel, the
// latency statistics and the game's statistics calls already have, read a few times a second.
#include "runtime/runtime.h"
#include <SDL3/SDL_log.h>
#include <string>

namespace remix {
  namespace {
    std::string driverName(VkPhysicalDevice device, const VkPhysicalDeviceProperties &properties, uint32_t instance) {
      if (instance < VK_API_VERSION_1_2 || properties.apiVersion < VK_API_VERSION_1_2)
        return std::to_string(properties.driverVersion);
      VkPhysicalDeviceDriverProperties names{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceProperties2 all{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &names};
      vkGetPhysicalDeviceProperties2(device, &all);
      return std::string(names.driverName) + " " + names.driverInfo;
    }
  } // namespace

  ui::HudSpace RemixNativeRuntime::drawHud() {
    const auto &panel = m_profiles.panel();
    const auto &settings = m_profiles.current();
    const auto choice = ui::hudChoice(panel, settings.hud);
    if (choice.shown != m_frameTimes.wanted()) {
      m_hud.reset();
      m_frameTimes.want(choice.shown);
    }
    if (settings.hud != m_hudSetting) {
      m_hudSetting = settings.hud;
      std::string unknown;
      ui::hudItemsFrom(m_hudSetting, &unknown);
      if (!unknown.empty())
        SDL_Log("OpenRemix: rtx.native.hud: no overlay line is called %s", unknown.c_str());
    }
    if (!choice.shown)
      return {};
    const int64_t now = latency::hostNanoseconds();
    if (m_hud.due(now, choice.items)) {
      const auto shows = [&](ui::HudItem item) { return (choice.items & ui::hudBit(item)) != 0; };
      ui::HudValues values;
      if (shows(ui::HudItem::Device)) {
        const auto device = uiDevice();
        values.api = device.api;
        values.device = device.name;
        if (m_hudDriver.empty())
          m_hudDriver = driverName(m_physicalDevice, m_properties, m_instanceApiVersion);
        values.driver = m_hudDriver;
      }
      const bool traced = m_pathTracer && m_backend == config::Backend::PathTrace;
      values.vsync = m_presenterVsync;
      values.renderer = traced ? "ray traced" : m_backend == config::Backend::ForwardPlus ? "Forward+" : "raster";
      values.outputWidth = values.renderWidth = m_swapchainExtent.width;
      values.outputHeight = values.renderHeight = m_swapchainExtent.height;
      if (const auto upscaling = traced ? reconstructionStatistics() : upscale::Statistics{}; upscaling.active) {
        values.renderWidth = upscaling.render.width;
        values.renderHeight = upscaling.render.height;
        values.upscaler = upscale::name(upscaling.backend);
      }
      latency::Summary latency;
      if (m_hud.costsDue(now)) {
        const auto memory = videoMemory();
        values.memoryUsed = int64_t(memory.used);
        values.memoryAllowed = int64_t(memory.allowed);
        latency = latencySummary();
        values.latency = &latency;
      }
      if (shows(ui::HudItem::Scene)) {
        const auto breakdown = frameBreakdown();
        values.meshes = int64_t(m_raster.meshCount());
        if (traced) {
          const auto lights = localLightStatistics();
          values.objects = int64_t(breakdown.traceInstances);
          values.surfaces = int64_t(breakdown.traceSurfaces);
          values.lights = int64_t(lights.lightCount);
          values.activeLights = int64_t(lights.activeLights);
        } else
          values.draws = int64_t(breakdown.rasterDraws);
      }
      values.textures = int64_t(m_raster.textures().size());
      if (m_pipelines) {
        const auto pipelines = m_pipelines->statistics();
        values.shaders = true;
        values.shadersDone = pipelines.completed;
        values.shadersAsked = pipelines.requested;
        values.shadersFailed = pipelines.failed;
      }
      if (m_gpuTimersEnabled)
        values.passes = &gpuPassTimings();
      m_hud.update(values, choice.items, now, m_frameTimes);
    }
    // A picture taken for a test or by the game shows the game, not this.
    if (m_screenshot.pendingFile())
      return {};
    const auto &io = ImGui::GetIO();
    const float scale = ImGui::GetStyle().FontScaleDpi;
    const float open = m_uiState != REMIXAPI_UI_STATE_NONE ? panel.width * scale : 0;
    // Behind every window, and part of none: it cannot take the mouse or the keyboard.
    return m_hud.draw(ImGui::GetBackgroundDrawList(), panel, io.DisplaySize, scale, panel.right ? 0 : open,
                      panel.right ? open : 0, m_frameTimes);
  }
} // namespace remix
