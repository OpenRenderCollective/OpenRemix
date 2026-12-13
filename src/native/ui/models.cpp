#include "ui/models.h"
#include "scene/types.h"
#include <imgui.h>
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace remix::ui {
  namespace {
    struct Stats {
      size_t vertices = 0, triangles = 0;
      bool skinned = false, sprite = false, deforming = false;

      Stats(const scene::Mesh &mesh, int surface = 0) : deforming(bool(mesh.updateStream)) {
        const size_t begin = surface ? size_t(surface - 1) : 0;
        const size_t end = surface ? size_t(surface) : mesh.surfaces.size();
        for (size_t i = begin; i < end; ++i) {
          const auto &s = *mesh.surfaces[i];
          vertices += s.vertices.size();
          triangles += s.indices.size() / 3;
          skinned |= s.bonesPerVertex != 0;
          sprite |= !s.sprite.empty();
        }
      }
      bool matches(int filter) const {
        switch (filter) {
        case 1:
          return !skinned && !sprite && !deforming;
        case 2:
          return skinned;
        case 3:
          return deforming;
        case 4:
          return sprite;
        default:
          return true;
        }
      }
    };

    struct Face {
      const scene::Vertex *vertices[3];
      ImVec2 points[3];
      float depth = 0, light = 0;
    };

    // Preview object-space data only. Sample across the whole index stream to bound
    // both CPU work and ImGui's vertex buffers, even for large world meshes.
    void preview(const scene::Mesh &mesh, int surface, size_t total, const ModelViewer::Camera &camera, bool wire,
                 ImVec2 origin, ImVec2 size, size_t budget) {
      auto *list = ImGui::GetWindowDrawList();
      const ImVec2 end(origin.x + size.x, origin.y + size.y);
      list->AddRectFilled(origin, end, IM_COL32(19, 24, 31, 255), 4);
      if (!total)
        return;
      const size_t count = std::min(total, budget);
      std::vector<Face> faces;
      faces.reserve(count);
      double low[3] = {INFINITY, INFINITY, INFINITY}, high[3] = {-INFINITY, -INFINITY, -INFINITY};
      size_t base = 0, index = surface ? size_t(surface - 1) : 0;
      for (size_t i = 0; i < count; ++i) {
        const size_t triangle = size_t(uint64_t(i) * total / count);
        while (triangle - base >= mesh.surfaces[index]->indices.size() / 3)
          base += mesh.surfaces[index++]->indices.size() / 3;
        const auto &s = *mesh.surfaces[index];
        auto &face = faces.emplace_back();
        for (int j = 0; j < 3; ++j) {
          const auto &v = s.vertices[s.indices[3 * (triangle - base) + j]];
          face.vertices[j] = &v;
          for (int k = 0; k < 3; ++k) {
            low[k] = std::min(low[k], double(v.position[k]));
            high[k] = std::max(high[k], double(v.position[k]));
          }
        }
      }
      const double diameter = std::hypot(high[0] - low[0], high[1] - low[1], high[2] - low[2]);
      if (diameter == 0)
        return;
      const float scale = .93f * std::min(size.x, size.y) * camera.zoom;
      const float c = std::cos(camera.yaw), s = std::sin(camera.yaw);
      const float cp = std::cos(camera.pitch), sp = std::sin(camera.pitch);
      for (auto &face : faces) {
        float p[3][3];
        for (int j = 0; j < 3; ++j) {
          auto coord = [&](int k) {
            return float((face.vertices[j]->position[k] - (low[k] + high[k]) * .5) / diameter);
          };
          const float x = coord(0), y = coord(1), z = coord(2);
          const float d = z * c - x * s;
          p[j][0] = x * c + z * s;
          p[j][1] = y * cp - d * sp;
          p[j][2] = y * sp + d * cp;
          face.depth += p[j][2];
          face.points[j] = {origin.x + size.x * .5f + camera.x + scale * p[j][0],
                            origin.y + size.y * .5f + camera.y - scale * p[j][1]};
        }
        for (int k = 0; k < 3; ++k) {
          p[1][k] -= p[0][k];
          p[2][k] -= p[0][k];
        }
        const float nx = p[1][1] * p[2][2] - p[1][2] * p[2][1];
        const float ny = p[1][2] * p[2][0] - p[1][0] * p[2][2];
        const float nz = p[1][0] * p[2][1] - p[1][1] * p[2][0];
        face.light = .28f + .72f * std::abs(-.35f * nx + .5f * ny + .79f * nz) /
                                std::max(1e-20f, std::sqrt(nx * nx + ny * ny + nz * nz));
      }
      if (!wire)
        std::sort(faces.begin(), faces.end(), [](const Face &a, const Face &b) { return a.depth < b.depth; });
      list->PushClipRect(origin, end, true);
      const auto flags = list->Flags;
      list->Flags &= ~(ImDrawListFlags_AntiAliasedFill | ImDrawListFlags_AntiAliasedLines);
      for (const auto &face : faces) {
        const auto &p = face.points;
        if (wire)
          list->AddTriangle(p[0], p[1], p[2], IM_COL32(125, 210, 238, 175));
        else {
          const float l = face.light;
          list->AddTriangleFilled(p[0], p[1], p[2], IM_COL32(int(170 * l), int(218 * l), int(244 * l), 255));
        }
      }
      list->Flags = flags;
      list->PopClipRect();
    }

    void inspect(const scene::Surface &s, ModelViewer &state) {
      if (!ImGui::CollapsingHeader("Vertex and polygon data"))
        return;
      const int triangles = int(s.indices.size() / 3);
      if (!triangles || s.vertices.empty())
        return;
      ImGui::TextDisabled("Surface-local indices start at zero.");
      ImGui::InputInt("Polygon", &state.polygon);
      state.polygon = std::clamp(state.polygon, 0, triangles - 1);
      ImGui::TextUnformatted("Vertices");
      for (int j = 0; j < 3; ++j) {
        const auto index = s.indices[3 * state.polygon + j];
        ImGui::SameLine();
        ImGui::PushID(j);
        char name[24];
        std::snprintf(name, sizeof(name), "%u", index);
        if (ImGui::SmallButton(name))
          state.vertex = int(index);
        ImGui::PopID();
      }
      ImGui::InputInt("Vertex", &state.vertex);
      state.vertex = std::clamp(state.vertex, 0, int(s.vertices.size()) - 1);
      const auto &v = s.vertices[state.vertex];
      ImGui::Text("Position   %.6g   %.6g   %.6g", v.position[0], v.position[1], v.position[2]);
      ImGui::Text("Normal     %.6g   %.6g   %.6g", v.normal[0], v.normal[1], v.normal[2]);
      ImGui::Text("UV         %.6g   %.6g", v.uv[0], v.uv[1]);
      ImGui::Text("RGBA       %.4g   %.4g   %.4g   %.4g", v.color[0], v.color[1], v.color[2], v.color[3]);
      for (size_t i = 0; i < s.bonesPerVertex; ++i) {
        const size_t offset = size_t(state.vertex) * s.bonesPerVertex + i;
        ImGui::Text("Bone %u   Weight %.6g", s.bones[offset], s.weights[offset]);
      }
    }
  } // namespace

  void drawModels(ModelViewer &state, const std::unordered_map<uint64_t, std::shared_ptr<scene::Mesh>> &meshes) {
    state.active = true;
    ImGui::TextWrapped("Click a model in the game to inspect it. Click again to cycle through layers.");
    if (state.missed)
      ImGui::TextDisabled("No pickable model under the cursor.");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##Model hash", "Find mesh hash (hex or decimal)", state.search, sizeof(state.search));
    ImGui::Combo("Geometry", &state.filter, "All\0Rigid\0Skinned\0Deforming\0Sprite\0");
    const char *query = state.search;
    if (query[0] == '0' && (query[1] == 'x' || query[1] == 'X'))
      query += 2;
    std::string hexQuery(query);
    for (char &ch : hexQuery)
      if (ch >= 'a' && ch <= 'f')
        ch -= 'a' - 'A';
    std::vector<uint64_t> items;
    items.reserve(meshes.size());
    for (const auto &[hash, mesh] : meshes) {
      if (state.filter && !Stats(*mesh).matches(state.filter))
        continue;
      if (*query) {
        char hex[24], decimal[24];
        std::snprintf(hex, sizeof(hex), "%016" PRIX64, hash);
        std::snprintf(decimal, sizeof(decimal), "%" PRIu64, hash);
        if (!std::strstr(hex, hexQuery.c_str()) && (query != state.search || !std::strstr(decimal, query)))
          continue;
      }
      items.push_back(hash);
    }
    std::sort(items.begin(), items.end());
    ImGui::Text("%zu of %zu registered meshes", items.size(), meshes.size());
    const float row = ImGui::GetTextLineHeightWithSpacing() * 3;
    if (ImGui::BeginChild("Model browser", {0, row * 3.2f}, ImGuiChildFlags_Borders)) {
      ImGuiListClipper clipper;
      clipper.Begin(int(items.size()), row);
      if (state.scroll) {
        auto it = std::lower_bound(items.begin(), items.end(), state.selected);
        if (it != items.end() && *it == state.selected)
          clipper.IncludeItemByIndex(int(it - items.begin()));
      }
      while (clipper.Step())
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
          const uint64_t hash = items[i];
          const auto &mesh = *meshes.at(hash);
          const Stats stats(mesh);
          const auto pos = ImGui::GetCursorScreenPos();
          char label[48];
          std::snprintf(label, sizeof(label), "##%016" PRIX64, hash);
          if (ImGui::Selectable(label, state.selected == hash, 0, {0, row - ImGui::GetStyle().ItemSpacing.y}))
            state.select(hash);
          if (hash == state.selected && state.scroll)
            ImGui::SetScrollHereY();
          const float side = row - ImGui::GetStyle().ItemSpacing.y;
          preview(mesh, 0, stats.triangles, {}, false, pos, {side, side}, 512);
          char text[128];
          std::snprintf(text, sizeof(text), "0x%016" PRIX64 "\n%zu vertices   %zu polygons", hash, stats.vertices,
                        stats.triangles);
          ImGui::GetWindowDrawList()->AddText({pos.x + row + 4, pos.y + row * .1f}, ImGui::GetColorU32(ImGuiCol_Text),
                                              text);
        }
      state.scroll = false;
    }
    ImGui::EndChild();
    if (!state.selected) {
      ImGui::TextDisabled("Choose a mesh to preview it.");
      return;
    }
    char hex[24], decimal[24];
    std::snprintf(hex, sizeof(hex), "0x%016" PRIX64, state.selected);
    std::snprintf(decimal, sizeof(decimal), "%" PRIu64, state.selected);
    ImGui::Text("Mesh %s", hex);
    if (ImGui::SmallButton("Copy hex"))
      ImGui::SetClipboardText(hex);
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy decimal"))
      ImGui::SetClipboardText(decimal);
    const auto found = meshes.find(state.selected);
    if (found == meshes.end()) {
      ImGui::TextDisabled("This mesh is no longer registered.");
      return;
    }
    const auto &mesh = *found->second;
    const Stats all(mesh);
    ImGui::TextWrapped("%zu vertices   %zu polygons (triangles)   %zu surfaces", all.vertices, all.triangles,
                       mesh.surfaces.size());
    ImGui::TextDisabled("Base geometry   %s%s%s%s", all.matches(1) ? "Rigid" : "", all.skinned ? "Skinned " : "",
                        all.deforming ? "Deforming " : "", all.sprite ? "Sprite" : "");
    if (state.surface < 0 || state.surface > int(mesh.surfaces.size()) || mesh.surfaces.size() == 1)
      state.surface = 0;
    if (mesh.surfaces.size() > 1 && ImGui::SliderInt("Surface", &state.surface, 0, int(mesh.surfaces.size()),
                                                     state.surface ? "%d" : "All", ImGuiSliderFlags_AlwaysClamp))
      state.vertex = state.polygon = 0;
    const Stats stats(mesh, state.surface);
    if (state.surface)
      ImGui::Text("Surface %d   %zu vertices   %zu polygons", state.surface, stats.vertices, stats.triangles);
    ImGui::Combo("View", &state.mode, "Shaded\0Wireframe\0");
    ImGui::SameLine();
    if (ImGui::Button("Reset view"))
      state.camera = {};
    const auto pos = ImGui::GetCursorScreenPos();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    const ImVec2 size(width, std::min(width * .8f, ImGui::GetFontSize() * 22));
    ImGui::InvisibleButton("##Model preview", size,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    auto &camera = state.camera;
    const auto &io = ImGui::GetIO();
    if (ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY))
      camera.zoom = std::clamp(camera.zoom * std::pow(1.15f, io.MouseWheel), .1f, 30.f);
    if (ImGui::IsItemActive()) {
      if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        camera.yaw += io.MouseDelta.x * .012f;
        camera.pitch += io.MouseDelta.y * .012f;
      } else {
        camera.x += io.MouseDelta.x;
        camera.y += io.MouseDelta.y;
      }
    }
    constexpr size_t budget = 16000;
    if (ImGui::IsItemVisible())
      preview(mesh, state.surface, stats.triangles, camera, state.mode == 1, pos, size, budget);
    ImGui::TextWrapped("Drag to orbit   Right-drag to pan   Wheel to zoom");
    if (stats.triangles > budget)
      ImGui::TextDisabled("Preview samples %zu triangles. Counts include all.", budget);
    if (state.surface || mesh.surfaces.size() == 1)
      inspect(*mesh.surfaces[state.surface ? state.surface - 1 : 0], state);
    else
      ImGui::TextDisabled("Select one surface to read vertex and polygon data.");
  }
} // namespace remix::ui
