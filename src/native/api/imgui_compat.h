/*
 * Copyright (c) 2024, NVIDIA CORPORATION. All rights reserved.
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

// Legacy C widget exports are inert. They never invoke client callbacks or access ImGui state.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#define RIMGUI_EXPORT __declspec(dllexport)
#define RIMGUI_CALL __stdcall
#else
#define RIMGUI_EXPORT __attribute__((visibility("default")))
#define RIMGUI_CALL
#endif

// Legacy callback signature; registration is inert.
typedef void(RIMGUI_CALL *PFN_remixapi_imgui_DrawCallback)(void *userData);

// --- Callback Registration ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_RegisterDrawCallback(PFN_remixapi_imgui_DrawCallback callback,
                                                                   void *userData);

RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_UnregisterDrawCallback(void);

RIMGUI_EXPORT void remixapi_imgui_InvokeDrawCallback();

RIMGUI_EXPORT int remixapi_imgui_HasDrawCallback();

// The name of the developer panel's tab that the draw callback fills (the game's or the
// wrapper's: "Garry's Mod"); "Plugin" where none was set, or null or an empty one. Copied.
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetDrawCallbackTitle(const char *title);
// Writes it to `out` (terminated; cut to `size`) and returns its length.
RIMGUI_EXPORT int remixapi_imgui_GetDrawCallbackTitle(char *out, int size);

// The developer panel's own widgets, for a draw callback's tab to look as the runtime's do.
// A panel (a section: a header with a disclosure triangle over a backdrop; one inside another
// is a subpanel): returns whether it is open, and what is drawn until EndPanel is its
// contents. EndPanel is called whether it is open or not.
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginPanel(const char *label, int defaultOpen);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndPanel(void);
// A checkbox as the panel's settings have it: the box in the control column, the label after.
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_OptionCheckbox(const char *label, int *v);
// A slider and a colour likewise: the label before, the field in the control column.
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_OptionSliderFloat(const char *label, float *v, float v_min, float v_max,
                                                               const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_OptionColorEdit3(const char *label, float *rgb);

RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_RegisterOverlayCallback(PFN_remixapi_imgui_DrawCallback callback,
                                                                      void *userData);

RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_UnregisterOverlayCallback(void);

RIMGUI_EXPORT void remixapi_imgui_InvokeOverlayCallback();

RIMGUI_EXPORT int remixapi_imgui_HasOverlayCallback();

// --- Windows ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_Begin(const char *name, int *p_open, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_End(void);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginChild(const char *str_id, float w, float h, int border, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndChild(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetNextWindowPos(float x, float y, int cond);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetNextWindowSize(float w, float h, int cond);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetNextWindowCollapsed(int collapsed, int cond);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetNextWindowFocus(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_GetWindowSize(float *out_w, float *out_h);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_GetWindowPos(float *out_x, float *out_y);

// --- Layout ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SameLine(float offset_from_start_x, float spacing);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Separator(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Spacing(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Dummy(float w, float h);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Indent(float indent_w);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Unindent(float indent_w);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_NewLine(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_BeginGroup(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndGroup(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_GetContentRegionAvail(float *out_w, float *out_h);

// --- ID Stack ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PushID_Str(const char *str_id);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PushID_Int(int int_id);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PopID(void);

// --- Text ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_Text(const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TextColored(float r, float g, float b, float a, const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TextWrapped(const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_BulletText(const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_LabelText(const char *label, const char *text);

// --- Controls ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_Button(const char *label, float w, float h);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_SmallButton(const char *label);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_Checkbox(const char *label, int *v);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_RadioButton(const char *label, int active);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_SliderFloat(const char *label, float *v, float v_min, float v_max,
                                                         const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_SliderInt(const char *label, int *v, int v_min, int v_max,
                                                       const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_SliderFloat2(const char *label, float *v, float v_min, float v_max,
                                                          const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_SliderFloat3(const char *label, float *v, float v_min, float v_max,
                                                          const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_DragFloat(const char *label, float *v, float v_speed, float v_min,
                                                       float v_max, const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_DragInt(const char *label, int *v, float v_speed, int v_min, int v_max,
                                                     const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_InputFloat(const char *label, float *v, float step, float step_fast,
                                                        const char *format);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_InputInt(const char *label, int *v, int step, int step_fast);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_InputText(const char *label, char *buf, uint32_t buf_size, int flags);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_ColorEdit3(const char *label, float *col);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_ColorEdit4(const char *label, float *col, int flags);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_ColorPicker3(const char *label, float *col);

// --- Combo ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginCombo(const char *label, const char *preview_value, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndCombo(void);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_Selectable(const char *label, int selected, int flags, float w, float h);

// --- Trees ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_CollapsingHeader(const char *label, int flags);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_TreeNode(const char *label);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TreePop(void);

// --- Tabs ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginTabBar(const char *str_id, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndTabBar(void);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginTabItem(const char *label, int *p_open, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndTabItem(void);

// --- Tables ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_BeginTable(const char *str_id, int column, int flags, float outer_w,
                                                        float outer_h, float inner_width);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndTable(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TableNextRow(int row_flags, float min_row_height);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_TableNextColumn(void);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_TableSetColumnIndex(int column_n);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TableSetupColumn(const char *label, int flags, float init_width_or_weight,
                                                               uint32_t user_id);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_TableHeadersRow(void);

// --- Tooltips ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_BeginTooltip(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_EndTooltip(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetTooltip(const char *text);

// --- Misc ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_ProgressBar(float fraction, float w, float h, const char *overlay);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_IsItemHovered(int flags);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_IsItemClicked(int mouse_button);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetItemDefaultFocus(void);

// --- Style ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PushStyleColor(int idx, float r, float g, float b, float a);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PopStyleColor(int count);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PushStyleVar_Float(int idx, float val);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PushStyleVar_Vec2(int idx, float x, float y);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PopStyleVar(int count);

// --- Plotting (ImPlot) ---
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_PlotBeginPlot(const char *title_id, float w, float h, int flags);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PlotEndPlot(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PlotPlotLine(const char *label_id, const float *values, int count);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_PlotPlotBars(const char *label_id, const float *values, int count,
                                                           double bar_size);

// --- DrawList ---
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_DrawList_AddLine(float x1, float y1, float x2, float y2, uint32_t col,
                                                               float thickness);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_DrawList_AddRect(float x1, float y1, float x2, float y2, uint32_t col,
                                                               float rounding, float thickness);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_DrawList_AddRectFilled(float x1, float y1, float x2, float y2,
                                                                     uint32_t col, float rounding);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_DrawList_AddText(float x, float y, uint32_t col, const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_GetDisplaySize(float *out_w, float *out_h);

// --- Viewport overlays and picking (overlay callback) ---
// The background draw list: over the rendered image, under every window (a
// host marking things in the scene). Mouse queries for picking in the
// viewport: a click that no window or item took.
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_BackgroundDrawList_AddCircle(float x, float y, float radius,
                                                                           uint32_t col, int segments,
                                                                           float thickness);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_BackgroundDrawList_AddText(float x, float y, uint32_t col,
                                                                         const char *text);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_GetMousePos(float *out_x, float *out_y);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_IsMouseClicked(int button);
RIMGUI_EXPORT int RIMGUI_CALL remixapi_imgui_IsAnyWindowHovered(void);
RIMGUI_EXPORT void RIMGUI_CALL remixapi_imgui_SetScrollHereY(float center_y_ratio);

#ifdef __cplusplus
}
#endif
