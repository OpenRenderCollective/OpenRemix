#pragma once
#include "platform/frame_latency.h"
#include "platform/frame_times.h"
#include "platform/gpu_timings.h"
#include "ui/hud_items.h"
#include <array>
#include <cstdint>
#include <imgui.h>
#include <optional>
#include <string>
#include <vector>

// The performance overlay (Alt+H): lines of text over the running game, after DXVK's HUD
// (docs/features/performance-overlay.md). It has no window and takes no input. This half knows
// nothing of Vulkan; runtime/hud.cpp gathers what it shows, from what is measured anyway.
namespace remix::ui {
  // What the runtime knows. Below 0, empty or false: not known, shown as "n/a".
  struct HudValues {
    std::string api{}, device{}, driver{};
    // What is rendered: the sizes (0: not known), the upscaler and the renderer.
    uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
    std::string upscaler{}, renderer{};
    bool vsync = false;
    int64_t memoryUsed = 0, memoryAllowed = 0; // bytes; allowed 0: not known
    int64_t meshes = -1, objects = -1, draws = -1, surfaces = -1, lights = -1, activeLights = -1;
    int64_t textures = -1;
    bool shaders = false; // the three below are known
    uint64_t shadersDone = 0, shadersAsked = 0, shadersFailed = 0;
    // The last frames' timestamps, read only when Hud::costsDue (as is the memory); null: none.
    const latency::Summary *latency = nullptr;
    // The newest frame with pass timers; null: none.
    const gpu::FrameTimings *passes = nullptr;
  };

  // What the last frames cost on average, from the Latency panel's timestamps. Milliseconds.
  struct HudCosts {
    double game = 0;      // from the frame's start to the host's Present
    double openremix = 0; // the handoff at its shortest (the rest of it is waiting), recording and submitting
    bool gpu = false;     // the two below are known
    double card = 0;      // the card's work on a frame, overlapping frames counted once
    double cardShare = 0; // of the time, 0 to 1
    std::string limit{};  // what holds the frame rate back; empty: not known
  };
  std::optional<HudCosts> hudCosts(const latency::Summary &summary, bool vsync);

  // The space the overlay took at the window's upper left and lower left, for notices shown there.
  struct HudSpace {
    float top = 0, bottom = 0;
  };

  // The shade lies behind the lines, over the game.
  struct HudColors {
    ImU32 label = IM_COL32(150, 195, 255, 255), normal = IM_COL32(240, 240, 240, 255),
          dim = IM_COL32(185, 185, 185, 255), warning = IM_COL32(255, 190, 90, 255), bad = IM_COL32(255, 160, 150, 255),
          shadow = IM_COL32(0, 0, 0, 204), shade = IM_COL32(0, 0, 0, 170);
  };

  class Hud {
  public:
    static constexpr int64_t textInterval = 250'000'000, costInterval = 1'000'000'000; // nanoseconds
    static constexpr size_t graphFrames = 240;

    // Whether the text is to be made anew: a few times a second, or for other lines.
    bool due(int64_t now, HudItems items) const {
      return !m_updated || items != m_items || now - m_updated >= textInterval;
    }
    // Whether that update also takes the costs and the memory: more often, they could not be read.
    bool costsDue(int64_t now) const { return !m_costsAt || now - m_costsAt >= costInterval; }
    void update(const HudValues &values, HudItems items, int64_t now, const FrameTimes &times);
    // Every frame. inset: the open panel's width, at the left and the right edge.
    HudSpace draw(ImDrawList *list, const config::PanelState &panel, ImVec2 display, float scale, float insetLeft,
                  float insetRight, const FrameTimes &times);
    // Hidden: forgets what it showed.
    void reset();

    enum class Tone : uint8_t { Normal, Dim, Warning, Bad };
    struct Line {
      std::string label{}, text{};
      Tone tone = Tone::Normal;
      bool graph = false;
    };
    static constexpr HudColors colors{};
    const std::vector<Line> &lines() const { return m_lines; }

  private:
    void takeCosts(const HudValues &values, int64_t now, const FrameTimes &times);
    std::vector<Line> m_lines;
    HudItems m_items = 0;
    int64_t m_updated = 0, m_costsAt = 0;
    std::optional<HudCosts> m_costs{};
    int64_t m_memoryUsed = 0, m_memoryAllowed = 0;
    uint64_t m_rendered = 0, m_generated = 0;
    double m_generatedShare = 0; // generated pictures for each rendered one
    std::array<float, FrameTimes::capacity> m_times{};
    // Widths as drawn last; they only grow, so that the right corners stand still.
    float m_labelWidth = 0, m_width = 0, m_measuredSize = 0;
    bool m_measure = true;
  };
} // namespace remix::ui
