#pragma once
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace remix::scene {
  struct Mesh;
}

namespace remix::ui {
  struct ModelViewer {
    char search[32]{};
    int filter = 0, mode = 0, surface = 0, vertex = 0, polygon = 0;
    uint64_t selected = 0;
    bool active = false, scroll = false, missed = false;
    float lastX = -1e9f, lastY = -1e9f;
    void select(uint64_t hash) {
      selected = hash;
      surface = vertex = polygon = 0;
      camera = {};
      missed = false;
      lastX = lastY = -1e9f;
    }
    struct Camera {
      float yaw = .4f, pitch = -.25f, zoom = 1, x = 0, y = 0;
    } camera;
  };
  void drawModels(ModelViewer &state, const std::unordered_map<uint64_t, std::shared_ptr<scene::Mesh>> &meshes);
} // namespace remix::ui
