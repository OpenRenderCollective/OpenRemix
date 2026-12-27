#pragma once
#include "scene/types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <vector>

namespace remix {
  class NativeResources;
}
// Blood that a host's hits throw (remixapi_CreateSplatterEXT): where its drops
// fly and land, and the tiles of blood they leave on the scene's still
// surfaces. A tile is a square of a plane with textures of its own, which the
// GPU writes (pathtrace/blood.cpp), drawn as an ordinary decal over the
// surfaces it covers. No GPU state lives here.
namespace remix::scene {
  // A tile's texels a side: `bloodRim` on each side repeat what lies beside it.
  inline constexpr uint32_t bloodSide = 256, bloodRim = 4, bloodInner = bloodSide - 2 * bloodRim;
  inline constexpr uint32_t bloodLevels = 6;              // of its textures
  inline constexpr uint32_t bloodPainted = 2 * bloodSide; // its colour's texels a side
  inline constexpr size_t maxBloodCanvases = 128;
  inline constexpr uint32_t bloodFliers = 2048;
  inline constexpr uint32_t maxBloodTiles = 1024;

  // The still meshes blood may land on, as the host's frame had them.
  struct BloodScene {
    struct Still {
      std::shared_ptr<const Mesh> mesh;
      Matrix model;
      // How light each of its surfaces makes the blood on it (1: as asked;
      // below 0: none stays there, glass and water).
      std::vector<float> shades;
    };
    std::vector<Still> meshes;
  };
  std::shared_ptr<const BloodScene> bloodScene(const NativeResources &resources);

  // Blood on a mesh of the host's (REMIXAPI_SPLATTER_CANVAS_EXT).
  struct BloodCanvas {
    std::shared_ptr<Texture> colour, surface;
    std::shared_ptr<Material> material;
    std::atomic<float> down[2] = {0.f, 0.f};
    std::atomic<bool> gone{false};
    float radius = 16; // half its width, world units
    std::array<float, 3> thin{}, deep{};
  };
  std::shared_ptr<BloodCanvas> bloodCanvas(uint64_t serial);

  // One hit (remixapi_SplatterInfoEXT), world units.
  struct Splatter {
    uint64_t serial = 0; // rising; the host's handle
    bool clear = false;  // every blood gone instead
    bool settled = false;
    float position[3] = {}, normal[3] = {0, 0, 1}, origin[3] = {};
    float radius = 16, amount = 1;
    float thin[3] = {}, deep[3] = {}; // linear colours of a film and of a pool
    uint32_t seed = 0;
    std::shared_ptr<const BloodScene> scene; // what it may land on
    std::shared_ptr<BloodCanvas> canvas;     // it lies on this instead, at position[0], [1] of its texture
  };
  enum class SplatterState : uint32_t { gone, pending, placed, failed };

  // A drop as it lands on a tile (blood.comp Stamp): millimetres from the
  // tile's corner.
  struct BloodStamp {
    float x = 0, y = 0, radius = 1, stretch = 1;
    float way[2] = {1, 0}, energy = 0, thick = 0;
    float centre[2] = {}; // of the splash it is part of, whose streaks it shows
    uint32_t seed = 0, pad = 0;
  };
  static_assert(sizeof(BloodStamp) == 48);

  // A drop in the air (vertex-skin.comp Flier).
  struct BloodFlier {
    float start[3] = {}, birth = 0;
    float velocity[3] = {}, seconds = 0;
    float colour[3] = {}, radius = 0;
  };
  static_assert(sizeof(BloodFlier) == 48);

  // The parts of a splash, in millimetres on the plane it strikes, before
  // anything stands in its way.
  struct BloodDrop {
    float x = 0, y = 0, radius = 1, stretch = 1;
    float way[2] = {1, 0}, energy = 0, thick = 0;
    float centre[2] = {};
    uint32_t seed = 0;
  };
  // `way`: along the plane, where the blood was going; steep: the sine of its
  // angle to the plane (1: head on); size 1: about 60 cm across.
  std::vector<BloodDrop> bloodPattern(uint32_t seed, const float way[2], float steep, float size, float amount);

  // Triangles as nine floats each, and the nearest a ray meets.
  struct BloodTriangles {
    std::vector<float> positions;
    std::vector<float> shades; // one each (BloodScene)
    size_t count() const { return positions.size() / 9; }
    // The distance along `way` (in its length), below 0: none; its triangle.
    float cast(const float from[3], const float way[3], float reach, size_t &triangle) const;
  };

  // What a wall's columns let run off at its foot into a tile of the floor
  // (blood.comp Feed): a cell's column there, and its distance off the wall.
  struct BloodFeed {
    uint64_t tile = 0; // the wall's
    float column[3] = {}, off[3] = {};
  };
  struct BloodTile {
    uint64_t serial = 0;
    std::shared_ptr<Texture> colour, surface; // RGBA: colour, cover; normal, roughness
    // Beside it on its plane, by serial (0: none): left, right, above, below.
    uint64_t beside[4] = {};
    float down[2] = {}; // gravity along its texture's axes, as a share of all of it
    float thin[3] = {}, deep[3] = {};
    double struck = 0, begun = 0; // when a drop last landed on it, and first (BloodFrame::now)
    bool settled = false;         // only what was there before it was seen: goes fast
    float fade = 1;               // below 1: making way for others
    uint32_t torn = 0;            // bits, as beside: the tile there made way for others
    double stirred = 0;           // when its blood last moved
    float millimetres = 2;        // a cell
    bool canvas = false;
    uint64_t group = 0;            // tiles that blood may pass between run together
    uint32_t seed = 0;             // of its surface's grain
    float grain[4] = {0, 0, 0, 1}; // its first cell on its plane; the way blood ran there first
    float foot[4] = {0, 0, 1, 0};  // blood.comp Job
    std::vector<BloodFeed> feeds;
  };
  struct BloodFrame {
    double now = 0;       // seconds
    uint64_t cleared = 0; // counts clearings
    std::vector<BloodTile> tiles;
    // Drops landing since the renderer last took any (BloodPatches::taken).
    struct Landing {
      uint64_t number = 0, tile = 0;
      BloodStamp stamp;
    };
    std::vector<Landing> landings;
    std::shared_ptr<const std::vector<BloodFlier>> fliers; // null: none in the air
    float gravity[3] = {};                                 // world units/s^2
  };

  // What the GPU found of a tile, frames later (blood.comp Report).
  struct BloodReport {
    uint64_t tile = 0;
    uint32_t moved = 0, wants = 0, low = ~0u, high = 0;
  };

  struct BloodSettings {
    float amount = 1, millimetres = 2;
    uint32_t tiles = 256;
    bool fly = true;
  };

  class BloodPatches {
  public:
    ~BloodPatches();
    // Takes the hits since the last frame, and adds the tiles' decals and the
    // drops in the air to the frame's draws.
    BloodFrame update(NativeResources &resources, const std::vector<Splatter> &splatters, const BloodSettings &settings,
                      double now, uint32_t up, float metersPerUnit);
    void clear();
    // The renderer has drawn every landing up to this number.
    std::atomic<uint64_t> taken{0};
    size_t tiles() const { return m_tiles.size(); }
    // The renderer's thread: what the GPU found.
    void report(const std::vector<BloodReport> &reports);

  private:
    struct Plane {
      uint64_t id = 0;
      float normal[3] = {}, across[3] = {}, along[3] = {}, distance = 0;
      float thin[3] = {}, deep[3] = {};
      uint64_t group = 0;
    };
    struct Entry {
      BloodTile tile;
      uint64_t plane = 0, splatter = 0; // the last hit on it
      int32_t place[2] = {};
      Draw draw;
      double going = -1;                         // since when it makes way
      std::shared_ptr<BloodTriangles> triangles; // the surfaces around, for the tiles it runs into
      Splatter hit;                              // whose blood it is
      uint32_t tried = 0;                        // where it cannot go on (BloodReport::wants)
      std::shared_ptr<BloodCanvas> canvas;
      float footNormal[3] = {}; // the floor's at its foot
    };
    // What a hit became, on a thread of its own.
    struct Site;
    struct Landed {
      BloodDrop drop;
      float point[3] = {}, normal[3] = {}, seconds = 0;
    };
    struct Flight {
      Splatter splatter;
      std::shared_ptr<BloodTriangles> triangles;
      std::vector<Landed> landed;
      std::vector<BloodFlier> fliers;
    };
    struct Waiting {
      double due = 0;
      uint64_t tile = 0;
      BloodStamp stamp;
    };
    static Flight fly(Site site);
    void place(Flight &flight, const BloodSettings &settings, double now);
    Plane &planeFor(const Splatter &splatter, const float point[3], const float normal[3]);
    Entry *tileAt(const Plane &plane, int32_t x, int32_t y, const std::shared_ptr<BloodTriangles> &triangles,
                  const Splatter &splatter, double now);
    Entry *find(uint64_t serial);
    void paint(const Splatter &splatter, const BloodSettings &settings, double now);
    void findFoot(Entry &entry, const Plane &plane);
    void follow(const BloodReport &report, double now);

    std::vector<Plane> m_planes;
    std::vector<Entry> m_tiles;
    std::vector<Waiting> m_waiting;
    std::vector<BloodFrame::Landing> m_landings;
    std::vector<std::future<Flight>> m_flights;
    std::vector<BloodFlier> m_fliers;
    std::shared_ptr<const std::vector<BloodFlier>> m_shown;
    std::shared_ptr<Mesh> m_flierMesh;
    std::shared_ptr<Material> m_flierMaterial;
    std::mutex m_reportLock;
    std::vector<BloodReport> m_reports;
    bool m_full = false;   // nearly as many tiles as may be
    double m_airborne = 0; // until when any drop flies
    size_t m_nextFlier = 0;
    uint64_t m_seen = 0, m_serial = 0, m_planeSerial = 0, m_landing = 0, m_cleared = 0, m_updates = 0;
    uint32_t m_up = 2;
    float m_units = 1, m_millimetres = 2; // metres a unit; millimetres a texel
  };
  // As many drops of six corners, which vertex-skin.comp places.
  std::shared_ptr<Mesh> dropMesh(uint32_t count);
} // namespace remix::scene
