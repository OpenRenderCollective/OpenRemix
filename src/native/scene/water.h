#pragma once
#include "scene/types.h"

#include <array>
#include <memory>
#include <mutex>
#include <vector>

namespace remix {
  class NativeResources;
}
namespace remix::scene {
  // The water whose surface the path tracer simulates (pathtrace/water.cpp):
  // which bodies are near the camera, and for each the moving mesh that stands
  // in for its flat surface.
  inline constexpr uint32_t waterSlots = 3;
  // One of them this frame. Places are along the plane's two axes, world units.
  struct WaterBody {
    uint64_t generation = 0; // 0: none; another water: another number
    float height = 0;
    float distance = 0;   // from the camera
    float centre[2] = {}; // of the mesh, which follows the camera in steps
    // Texture coordinates as an affine function of the place (a, b, c each).
    float uv[2][3] = {};
    // Where the mesh takes the flat surface's place: maskSide^2 cells, a bit
    // each, rows along the first axis. Only cells the water covers whole.
    std::shared_ptr<const std::vector<uint32_t>> mask;
    float maskOrigin[2] = {}, maskCell = 1;
    bool seen = true; // some of it, near enough for the mesh, is in the camera's view or beside it
  };
  inline constexpr uint32_t waterMaskSide = 128;
  struct WaterFrame {
    std::array<WaterBody, waterSlots> bodies;
    uint32_t up = 2;
    float unitsPerMeter = 1;
  };
  // The mesh: nested square rings of waterRingCells a side, each four times as
  // coarse as the one inside it (metres).
  inline constexpr uint32_t waterRings = 3, waterRingCells = 128;
  inline constexpr float waterRingSpacing = .08f;
  inline constexpr float waterMeshReach = waterRingSpacing * waterRingCells / 2 * 16;

  // The spray over a body: as many drops, octahedra that vertex-skin.comp places.
  inline constexpr uint32_t waterDrops = 8192;

  // Water: a translucent body with Source's water normals.
  bool waterMaterial(const Material &material);

  class WaterBodies {
  public:
    // Finds the scene's water (every so often), picks the nearest bodies and
    // adds the meshes of those the camera sees to the frame's draws. clip: its
    // world to clip matrix (null: it sees all).
    WaterFrame update(NativeResources &resources, const float eye[3], uint32_t up, float metersPerUnit,
                      bool spray = false, const float *clip = nullptr);

    // The water over a place: its surface's height, where `p` lies below it by
    // up to `deep`. Any thread; what the last find saw.
    bool surfaceOver(const float p[3], float deep, float &height) const;

  private:
    struct Sheet {
      float height = 0;
      std::vector<std::array<float, 6>> triangles;
    };
    struct Sheets {
      uint32_t up = 2;
      std::vector<Sheet> all;
    };
    mutable std::mutex m_sheetLock;
    std::shared_ptr<const Sheets> m_sheets;
    struct Group { // level triangles of one material at one height
      const Material *material = nullptr;
      Draw draw; // of the first
      float height = 0;
      std::vector<std::array<float, 6>> triangles; // three places
      std::vector<std::array<float, 4>> boxes;     // per scene surface: low, high
      uint64_t hash = 0;
    };
    void find(const NativeResources &resources, uint32_t up);
    static void cover(const Group &group, float metersPerUnit, WaterBody &body);
    std::shared_ptr<Mesh> mesh(uint32_t up, float metersPerUnit);
    void addSpray(NativeResources &resources, const Draw &water);

    std::vector<Group> m_groups;
    std::array<WaterBody, waterSlots> m_bodies;
    std::array<uint64_t, waterSlots> m_hashes{};
    std::shared_ptr<Mesh> m_mesh, m_drops;
    std::shared_ptr<Material> m_dropMaterial;
    uint32_t m_meshUp = 0;
    float m_meshUnits = 0;
    uint64_t m_updates = 0, m_generation = 0;
  };
} // namespace remix::scene
