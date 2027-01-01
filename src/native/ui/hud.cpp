#include "ui/hud.h"
#include "runtime/profiles.h"
#include "ui/theme.h"
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <utility>

namespace remix::ui {
  namespace {
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    std::string format(const char *pattern, ...) {
      char text[512];
      va_list values;
      va_start(values, pattern);
      std::vsnprintf(text, sizeof(text), pattern, values);
      va_end(values);
      return text;
    }
    std::string count(int64_t value) {
      if (value < 0)
        return "n/a";
      std::string text = std::to_string(value);
      for (int at = int(text.size()) - 3; at > 0; at -= 3)
        text.insert(size_t(at), ",");
      return text;
    }
    std::string gibibytes(int64_t bytes) { return format("%.2f", double(bytes) / double(1ull << 30)); }

    void shadowed(ImDrawList *list, float size, ImVec2 at, ImU32 color, ImU32 shadow, const char *begin,
                  const char *end) {
      const float o = std::max(1.f, std::round(size / 16));
      auto *font = ImGui::GetFont();
      list->AddText(font, size, ImVec2(at.x + o, at.y + o), shadow, begin, end);
      list->AddText(font, size, at, color, begin, end);
    }
    float widthOf(const std::string &text, float size) {
      return ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0, text.data(), text.data() + text.size()).x;
    }
    // Where what follows a tab begins, from the start of the line's text.
    float tabOf(float size) { return std::round(size * 4.2f); }
  } // namespace

  std::optional<HudCosts> hudCosts(const latency::Summary &summary, bool vsync) {
    const auto &frames = summary.frames;
    if (frames.size() < 8)
      return std::nullopt;
    HudCosts out;
    const auto average = [&](latency::Stage stage) { return summary.stage[stage].average; };
    out.game = average(latency::Simulation);
    // As latency::Recorder::recent counts a frame's own work.
    out.openremix = average(latency::Submit) + summary.stage[latency::Handoff].minimum;
    if (!summary.gpu)
      return out;
    // A frame may begin on the card while it still works on the one before.
    const int64_t first = frames.front().at[latency::GpuEnd];
    int64_t end = first, busy = 0;
    for (size_t i = 1; i < frames.size(); ++i) {
      const int64_t from = std::max(end, frames[i].at[latency::GpuStart]), to = frames[i].at[latency::GpuEnd];
      if (to > from) {
        busy += to - from;
        end = to;
      }
    }
    if (end <= first)
      return out;
    out.gpu = true;
    out.card = double(busy) / 1e6 / double(frames.size() - 1);
    out.cardShare = double(busy) / double(end - first);
    if (out.cardShare >= .95) {
      // A frame that waits for a free picture of the screen counts as the card's work.
      out.limit = vsync ? "the graphics card, or the screen (V-Sync)" : "the graphics card";
      return out;
    }
    const std::pair<double, const char *> parts[] = {{out.game, "the processor: the game's own frame"},
                                                     {out.openremix, "the processor: OpenRemix's work"},
                                                     {average(latency::Present), "showing the picture"},
                                                     {average(latency::Hold), "the low latency wait"}};
    const auto slower = [](const auto &a, const auto &b) { return a.first < b.first; };
    out.limit = std::max_element(std::begin(parts), std::end(parts), slower)->second;
    return out;
  }

  void Hud::reset() {
    m_lines.clear();
    m_items = 0;
    m_updated = m_costsAt = 0;
    m_costs.reset();
    m_memoryUsed = m_memoryAllowed = 0;
    m_rendered = m_generated = 0;
    m_generatedShare = 0;
    m_labelWidth = m_width = 0;
  }

  void Hud::takeCosts(const HudValues &values, int64_t now, const FrameTimes &times) {
    if (!costsDue(now))
      return;
    m_costsAt = now;
    m_costs = values.latency ? hudCosts(*values.latency, values.vsync) : std::nullopt;
    m_memoryUsed = values.memoryUsed;
    m_memoryAllowed = values.memoryAllowed;
    const uint64_t rendered = times.pictures(FrameTimes::Rendered), generated = times.pictures(FrameTimes::Generated);
    m_generatedShare = rendered > m_rendered && generated >= m_generated
                           ? double(generated - m_generated) / double(rendered - m_rendered)
                           : 0;
    m_rendered = rendered;
    m_generated = generated;
  }

  void Hud::update(const HudValues &v, HudItems chosen, int64_t now, const FrameTimes &times) {
    if (chosen != m_items)
      m_labelWidth = m_width = 0;
    m_items = chosen;
    m_updated = now;
    m_measure = true;
    takeCosts(v, now, times);
    m_lines.clear();
    const auto has = [&](HudItem item) { return (chosen & hudBit(item)) != 0; };
    const auto add = [&](const char *label, std::string text, Tone tone = Tone::Normal) {
      // One line each: what a driver or a cause has to say may be long.
      if (text.size() > 120)
        text = text.substr(0, 117) + "...";
      m_lines.push_back({label, std::move(text), tone});
    };

    if (has(HudItem::Device)) {
      add("Card", v.device.empty() ? "n/a" : v.device);
      add("Driver", (v.driver.empty() ? "n/a" : v.driver) + (v.api.empty() ? "" : ", " + v.api));
    }
    if (has(HudItem::Resolution)) {
      std::string text = "n/a";
      if (v.outputWidth) {
        text = v.renderWidth == v.outputWidth && v.renderHeight == v.outputHeight
                   ? format("%ux%u", v.outputWidth, v.outputHeight)
                   : format("%ux%u, shown at %ux%u", v.renderWidth, v.renderHeight, v.outputWidth, v.outputHeight);
        text += (v.upscaler.empty() ? "" : ", " + v.upscaler) + ", " + v.renderer + (v.vsync ? ", V-Sync" : "");
      }
      add("Picture", text);
    }
    if (has(HudItem::Fps)) {
      const size_t all = times.intervals(m_times.data(), m_times.size());
      double second = 0, ten = 0;
      size_t recent = 0, kept = 0;
      for (; kept < all && ten < 10000; ++kept) {
        const double time = double(m_times[all - 1 - kept]);
        ten += time;
        if (second < 1000)
          second += time, ++recent;
      }
      if (recent && second > 0) {
        const double fps = 1000 * double(recent) / second;
        std::string text = format("%.1f fps", fps);
        if (m_generatedShare > 0)
          text += format(", %.0f shown with the generated pictures", fps * (1 + m_generatedShare));
        add("Frame rate", text);
        const auto sorted = m_times.begin() + ptrdiff_t(all - kept);
        std::sort(sorted, sorted + ptrdiff_t(kept));
        // Of a few frames there is no such thing as the slowest hundredth.
        const auto under = [&](double share, size_t needed) -> std::string {
          return kept < needed ? "n/a" : format("%.1f", double(sorted[ptrdiff_t(share * double(kept))]));
        };
        add("Frame time", format("%.1f ms, 95%% under ", second / double(recent)) + under(.95, 20) + ", 99% under " +
                              under(.99, 100));
      } else {
        add("Frame rate", "n/a");
        add("Frame time", "n/a");
      }
    }
    if (has(HudItem::FrameTimes)) {
      m_lines.push_back({"", "", Tone::Normal, true});
    }
    if (has(HudItem::Gpu))
      add("Card time", m_costs && m_costs->gpu
                           ? format("%.1f ms a frame, busy %.0f%% of the time", m_costs->card, 100 * m_costs->cardShare)
                           : "n/a");
    if (has(HudItem::Cpu))
      add("Processor", m_costs ? format("game %.1f ms, OpenRemix %.1f ms", m_costs->game, m_costs->openremix) : "n/a");
    if (has(HudItem::Limit))
      add("Limited by", m_costs && !m_costs->limit.empty() ? m_costs->limit : "n/a");
    if (has(HudItem::Memory))
      add("Card memory",
          m_memoryAllowed ? gibibytes(m_memoryUsed) + " of " + gibibytes(m_memoryAllowed) + " GiB" : "n/a",
          m_memoryUsed > m_memoryAllowed            ? Tone::Bad
          : m_memoryUsed > m_memoryAllowed / 10 * 9 ? Tone::Warning
                                                    : Tone::Normal);
    if (has(HudItem::Scene)) {
      add("Scene", count(v.meshes) + " meshes, " +
                       (v.draws >= 0 ? count(v.draws) + " draws"
                                     : count(v.objects) + " objects, " + count(v.surfaces) + " surfaces"));
      add("Lights", v.lights >= 0 ? count(v.lights) + " in the scene, " + count(v.activeLights) + " in use" : "n/a");
    }
    if (has(HudItem::Textures))
      add("Textures", v.textures < 0 ? "n/a" : count(v.textures) + " loaded");
    if (has(HudItem::Compiler)) {
      std::string text = "n/a";
      if (v.shaders) {
        const bool busy = v.shadersDone < v.shadersAsked;
        text = busy ? "compiling, " + count(int64_t(v.shadersDone)) + " of " + count(int64_t(v.shadersAsked)) + " done"
                    : "all " + count(int64_t(v.shadersDone)) + " done";
        if (v.shadersFailed)
          text += ", " + count(int64_t(v.shadersFailed)) + " failed";
      }
      add("Shaders", text, v.shadersFailed ? Tone::Bad : v.shadersDone < v.shadersAsked ? Tone::Warning : Tone::Normal);
    }
    if (has(HudItem::Passes)) {
      if (!v.passes || !v.passes->available)
        add("Passes", "n/a (GPU pass timers are off)", Tone::Dim);
      else {
        const auto order = gpu::byCost(*v.passes);
        const char *label = "Passes";
        for (size_t i = 0; i < std::min<size_t>(order.size(), 10); ++i) {
          const auto &pass = v.passes->passes[order[i]];
          add(std::exchange(label, ""), format("%.2f ms\t%s", pass.selfMilliseconds, pass.name));
        }
        if (order.empty())
          add("Passes", "n/a", Tone::Dim);
      }
    }
  }

  HudSpace Hud::draw(ImDrawList *list, const config::PanelState &panel, ImVec2 display, float scale, float insetLeft,
                     float insetRight, const FrameTimes &times) {
    HudSpace space;
    if (m_lines.empty())
      return space;
    const float size = std::round(theme::fontSize * scale * std::clamp(panel.hudSize, .5f, 3.f)), em = size / 14;
    const float step = std::round(size * 1.25f), margin = std::round(10 * em), graphHeight = std::round(56 * em);
    if (size != std::exchange(m_measuredSize, size))
      m_labelWidth = m_width = 0, m_measure = true;
    if (std::exchange(m_measure, false)) {
      for (const auto &line : m_lines)
        m_labelWidth = std::max(m_labelWidth, line.label.empty() ? 0 : widthOf(line.label, size) + 12 * em);
      for (const auto &line : m_lines)
        m_width = std::max(m_width, m_labelWidth +
                                        (line.graph ? float(graphFrames) * em
                                                    : widthOf(line.text, size) +
                                                          tabOf(size) * float(line.text.find('\t') != line.text.npos)));
    }
    float height = 0;
    for (const auto &line : m_lines)
      height += line.graph ? graphHeight + step * .5f : step;
    const bool right = panel.hudCorner & 1, bottom = panel.hudCorner & 2;
    ImVec2 at(right ? std::max(insetLeft + margin, display.x - insetRight - margin - std::ceil(m_width))
                    : insetLeft + margin,
              bottom ? std::max(margin, display.y - margin - height) : margin);
    at.x = std::round(at.x), at.y = std::round(at.y);
    if (!right)
      (bottom ? space.bottom : space.top) = height + 2 * margin;

    const float edge = std::round(6 * em);
    list->AddRectFilled(ImVec2(at.x - edge, at.y - edge),
                        ImVec2(at.x + std::ceil(m_width) + edge, at.y + height + edge), colors.shade, edge);
    for (const auto &line : m_lines) {
      const ImVec2 text(at.x + std::round(m_labelWidth), at.y);
      if (!line.label.empty())
        shadowed(list, size, at, colors.label, colors.shadow, line.label.data(), line.label.data() + line.label.size());
      if (!line.graph) {
        const ImU32 color = line.tone == Tone::Dim       ? colors.dim
                            : line.tone == Tone::Warning ? colors.warning
                            : line.tone == Tone::Bad     ? colors.bad
                                                         : colors.normal;
        const char *first = line.text.data(), *end = first + line.text.size();
        const char *tab = std::find(first, end, '\t');
        shadowed(list, size, text, color, colors.shadow, first, tab);
        if (tab != end)
          shadowed(list, size, ImVec2(text.x + tabOf(size), text.y), color, colors.shadow, tab + 1, end);
        at.y += step;
        continue;
      }
      // The newest frame at the right. As high as 33.3 ms, or more in steps when frames take longer.
      std::array<float, graphFrames> newest;
      const size_t count = times.intervals(newest.data(), newest.size());
      float most = 0;
      for (size_t i = 0; i < count; ++i)
        most = std::max(most, newest[i]);
      const float top = most <= 33.4f ? 33.4f : most <= 66.7f ? 66.7f : most <= 200 ? 200.f : 1000.f;
      const float left = text.x, width = float(graphFrames) * em, base = at.y + graphHeight;
      for (size_t i = 0; i < count; ++i) {
        const float x = left + float(graphFrames - count + i) * em;
        const float high = std::max(1.f, graphHeight * std::min(1.f, newest[i] / top));
        list->AddRectFilled(ImVec2(x, base - high), ImVec2(x + em, base),
                            newest[i] > 16.7f ? colors.warning : colors.label);
      }
      const float sixty = std::round(base - graphHeight * 16.7f / top);
      list->AddRectFilled(ImVec2(left, sixty - 1), ImVec2(left + width, sixty + std::max(1.f, std::round(em)) + 1),
                          colors.shadow);
      list->AddRectFilled(ImVec2(left, sixty), ImVec2(left + width, sixty + std::max(1.f, std::round(em))),
                          colors.normal);
      char note[48];
      const float small = std::round(size * .85f);
      int length = std::snprintf(note, sizeof(note), "16.7 ms");
      shadowed(list, small, ImVec2(left + 3 * em, sixty - small - em), colors.normal, colors.shadow, note,
               note + length);
      if (count) {
        length = std::snprintf(note, sizeof(note), "highest %.1f ms", double(most));
        const float wide = ImGui::GetFont()->CalcTextSizeA(small, FLT_MAX, 0, note, note + length).x;
        shadowed(list, small, ImVec2(left + width - wide - 3 * em, at.y), colors.normal, colors.shadow, note,
                 note + length);
      }
      at.y += graphHeight + step * .5f;
    }
    return space;
  }
} // namespace remix::ui
