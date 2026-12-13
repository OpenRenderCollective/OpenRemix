#include "ui/models.h"
#include "scene/types.h"
#include <imgui_internal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace remix;

static void require(bool ok, const char *message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

int main() {
  ImGui::CreateContext();
  auto &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.DisplaySize = {800, 1200};
  io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
  unsigned char *pixels;
  int w, h;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
  ui::ModelViewer state;
  std::unordered_map<uint64_t, std::shared_ptr<scene::Mesh>> meshes;
  auto frame = [&] {
    ImGui::NewFrame();
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::SetNextWindowPos({0, 0});
    ImGui::Begin("Models");
    ImGui::GetStateStorage()->SetInt(ImGui::GetID("Vertex and polygon data"), 1);
    ImGui::LogToBuffer();
    ui::drawModels(state, meshes);
    std::string text = ImGui::GetCurrentContext()->LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    return text;
  };
  require(frame().find("0 of 0") != std::string::npos, "Empty browser");
  constexpr uint64_t id = 0xfedcba9876543210ull;
  auto surface = std::make_shared<scene::Surface>();
  surface->vertices.resize(4);
  surface->vertices[1].position[0] = 1;
  surface->vertices[2].position[1] = 1;
  surface->vertices[3].position[2] = 1;
  surface->indices = {0, 1, 2, 0, 2, 3};
  auto &mesh = meshes[id];
  mesh = std::make_shared<scene::Mesh>();
  mesh->surfaces = {surface, surface};
  mesh->updateStream = std::make_shared<scene::MeshUpdateStream>();
  state.select(id);
  state.filter = 3;
  std::memcpy(state.search, "0xfeDc", 7);
  auto text = frame();
  require(text.find("1 of 1") != std::string::npos && text.find("0xFEDCBA9876543210") != std::string::npos,
          "Hash filtering and full selected ID");
  require(text.find("8 vertices") != std::string::npos && text.find("4 polygons") != std::string::npos, "Mesh totals");
  state.surface = 2;
  state.mode = 1;
  state.filter = 2;
  text = frame();
  require(text.find("0 of 1") != std::string::npos && text.find("2 polygons") != std::string::npos,
          "Surface totals and skinned filter");
  surface->bonesPerVertex = 1;
  surface->weights.resize(4, 1.f);
  surface->bones.resize(4, 42);
  state.vertex = 99;
  state.polygon = -1;
  text = frame();
  require(state.vertex == 3 && state.polygon == 0 && text.find("Bone 42") != std::string::npos &&
              text.find("1 of 1") != std::string::npos,
          "Vertex and polygon bounds and skinning data");
  mesh->surfaces.resize(1);
  surface->indices.resize(60000, 0);
  state.filter = 0;
  text = frame();
  require(!state.surface && text.find("20000 polygons") != std::string::npos &&
              text.find("samples 16000") != std::string::npos,
          "Replacement and large mesh sampling");
  meshes.clear();
  require(frame().find("no longer registered") != std::string::npos, "Retired mesh");
  ImGui::DestroyContext();
}
