#pragma once
#include "scene/types.h"
#include <chrono>
#include <remix/remix_native_ext.h>
#include <map>
#include <tuple>

namespace remix::scene {
  // Cached, deterministic area quadrature in UV space. No emission texture reads
  // occur in lighting rays. Texture snapshots own the cache's lifetime.
  std::array<float, 3> triangleEmission(const Draw &draw, uint32_t triangle, const float *uvTransform);
  // What of a blended draw's coverage scales its emitted light (emission.cpp):
  // the texture's alpha, the vertices', and a factor for the whole draw.
  struct EmissionCoverage {
    bool texture = false, vertex = false;
    float scale = 1;
  };
  EmissionCoverage emissionCoverage(const Draw &draw);
  // The mean linear colour of a texture's texels (a compressed texture's
  // preview level); zero when it keeps none to read, or is dynamic.
  std::array<float, 3> textureMeanColor(const Texture &texture);
  SphereLight triangleEmitter(const Draw &draw, uint32_t triangle, const std::array<float, 3> &radiance,
                              const std::array<std::array<float, 3>, 3> *merged = nullptr);
  // Excludes texture contents and sprite frame: only animation may be smoothed.
  uint64_t emissionHistoryKey(const Draw &draw, uint32_t triangle);
  // Reduce immutable geometry once per emission/UV snapshot. Keep only luminous
  // triangles: a shared terrain atlas usually leaves most of the mesh black.
  // World transforms, skinning, identities and sidedness are applied per frame.
  // Emissive estimates that read a dynamic texture
  // (remixapi_TextureInfoDynamicEXT) follow its pixels at a low rate: once they
  // changed, a material's estimates are made again when they are this old, or
  // older when making them was expensive (under 2% of the time between two).
  // Until then every surface of the material keeps the previous image's values.
  inline constexpr double dynamicEmissionSeconds = REMIXAPI_DYNAMIC_TEXTURE_EMISSION_SECONDS_EXT;
  class SurfaceEmissionCache {
  public:
    struct Triangle {
      uint32_t index = 0;
      std::array<float, 3> radiance{};
      uint64_t layout = 0;
      // A lamp that stands for several triangles (mergeDistance) has corners of
      // its own, in the surface's space; index is then the strongest of them.
      bool merged = false;
      std::array<std::array<float, 3>, 3> corners{};
    };
    using Reduction = std::vector<Triangle>;
    std::shared_ptr<const Reduction> reduce(const Draw &draw, const std::array<float, 4> &uv);
    // The draw's emitters, triangleEmitter of each triangle of its reduction
    // (in its order) times the draw's coverage scale: kept while the draw's
    // identity, surface, transform, sidedness, coverage scale and reduction
    // stay the same (a prop at rest is not transformed
    // again every frame). Skinned draws are made each time. A list once
    // returned is never changed (frames hold it).
    std::shared_ptr<const std::vector<SphereLight>> emitters(const Draw &draw,
                                                             const std::shared_ptr<const Reduction> &reduction);
    // Also drops the emitters no draw asked for since the last prune.
    void prune();
    // Scenes with very many glowing triangles (0: off, every triangle is its
    // own light and is estimated at once). Above 0, in scene units:
    // - triangles of a surface nearer to each other than this that lie in one
    //   patch become one light at their centre of light, as wide as they
    //   spread: the sum stays as it was, colour by colour;
    // - larger surfaces are estimated on a thread of the cache's own and give
    //   light by a part of their triangles until that is done, instead of
    //   holding up the frame.
    float mergeDistance = 0;
    // Triangles a joined patch's light has at most, 1 or 2: a rectangle or
    // strip is covered whole only by two.
    uint32_t lampsPerPatch = 2;
    // Counts surfaces finished in the background. What reduce() returned
    // while `pending` changed is to be asked for again after it moved on.
    uint64_t finished() const;
    uint64_t pending = 0;
    ~SurfaceEmissionCache();
    // Waits for the surfaces being estimated (tests).
    void wait() const;
    size_t emitterHint = 0; // prepareTraceFrame's emitters last time
    bool enabled = true;    // off: no surface's triangles become lights
    void enable(bool on);   // off: forgets every surface as well
    size_t cachedSurfaces() const { return surfaces.size(); }

  private:
    struct Emitters {
      std::shared_ptr<const Reduction> reduction;
      std::weak_ptr<Surface> surface;
      Matrix model{};
      float coverage = 1; // emissionCoverage's scale
      uint64_t instanceId = 0, used = 0;
      uint32_t instanceIndex = 0, surfaceIndex = 0;
      bool doubleSided = false;
      std::shared_ptr<std::vector<SphereLight>> lights;
    };
    std::unordered_map<uint64_t, Emitters> emitterEntries;
    uint64_t emitterFrame = 1;
    // ..., the coverage the estimate weighs by (1 texture alpha, 2 vertex alpha).
    using Key = std::tuple<std::array<float, 3>, std::array<float, 4>, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                           uint8_t, std::array<float, 4>, uint8_t, int8_t, uint8_t>;
    // Last: the merge cell's power of two, lampsPerPatch.
    struct Estimate; // being made in the background
    struct Background;
    std::shared_ptr<Background> background;
    size_t estimatedNow = 0; // triangles reduced in place since the last prune
    size_t quickNow = 0;     // and those read for surfaces whose estimate is being made
    struct Entry {
      std::weak_ptr<Texture> texture;
      bool textured = false;
      std::shared_ptr<const Reduction> reduction;
      std::weak_ptr<Texture> albedo; // self-illuminated materials only
      bool colored = false;
      // Material::emissionSerial the reduction was made from (dynamic textures).
      uint64_t serial = 0;
      std::shared_ptr<Estimate> estimate; // reduction is null until it is done
    };
    struct SurfaceEntries {
      std::weak_ptr<Surface> owner;
      std::map<Key, Entry> entries;
      // The last estimate finished in the background: shown while the next one
      // is made (a glow that changes its colour).
      std::shared_ptr<const Reduction> latest;
    };
    std::unordered_map<const Surface *, SurfaceEntries> surfaces;
  };
  // Every triangle of a reduction as an emitter (triangleEmitter), its radiance
  // times the draw's coverage scale (emissionCoverage), in its order,
  // with the surface's group and their spatial ranks: a Morton order of the
  // triangles' centers in object space, so a rigid prop keeps them as it moves.
  void triangleEmitters(const Draw &draw, const SurfaceEmissionCache::Reduction &reduction,
                        std::vector<SphereLight> &out);
  class EmissionHistory {
  public:
    void begin(uint64_t world, double seconds, uint32_t mode); // 0 raw, 1 smooth, 2 diagnostic freeze
    void apply(SphereLight &light, uint64_t layout);
    void end();
    size_t size() const { return entries.size(); }
    double rawChange = 0, filteredChange = 0;

  private:
    struct Entry {
      uint64_t layout = 0, seen = 0;
      std::array<float, 3> raw{}, filtered{};
    };
    std::unordered_map<uint64_t, Entry> entries;
    uint64_t world = 0, sequence = 0;
    uint32_t mode = 0;
    double time = 0, alpha = 1;
  };
} // namespace remix::scene
