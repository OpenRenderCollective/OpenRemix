// The water whose surface is simulated: found by its material, covered by the
// moving mesh where it is whole, and the mesh itself without gaps.
#include "scene/resources.h"
#include "scene/water.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>

using remix::NativeResources;
using namespace remix::scene;

namespace {
  void require(bool condition, const char *what) {
    if (!condition) {
      std::fprintf(stderr, "%s\n", what);
      std::exit(1);
    }
  }
  std::shared_ptr<Material> water() {
    auto m = std::make_shared<Material>();
    m->transmission = true;
    m->transmittanceDistance = 100;
    m->normalEncoding = 5;
    return m;
  }
  // Level rectangles (x, y, x, y) at a height, z up, mapped a hundredth of a UV a unit.
  Draw sheet(std::shared_ptr<Material> material, float height, const std::vector<std::array<float, 4>> &parts) {
    auto surface = std::make_shared<Surface>();
    for (const auto &r : parts) {
      const auto base = uint32_t(surface->vertices.size());
      for (int i = 0; i < 4; ++i) {
        Vertex v{};
        v.position[0] = i == 1 || i == 2 ? r[2] : r[0];
        v.position[1] = i >= 2 ? r[3] : r[1];
        v.position[2] = height;
        v.uv[0] = v.position[0] * .01f + 3;
        v.uv[1] = v.position[1] * -.02f;
        surface->vertices.push_back(v);
      }
      for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
        surface->indices.push_back(base + i);
    }
    Draw draw;
    draw.mesh = std::make_shared<Mesh>();
    draw.mesh->surfaces.push_back(surface);
    draw.surface = surface;
    draw.material = std::move(material);
    draw.instanceId = 1;
    return draw;
  }
  bool covered(const WaterBody &body, float x, float y) {
    const int cx = int(std::floor((x - body.maskOrigin[0]) / body.maskCell)),
              cy = int(std::floor((y - body.maskOrigin[1]) / body.maskCell));
    if (cx < 0 || cy < 0 || cx >= int(waterMaskSide) || cy >= int(waterMaskSide))
      return false;
    const uint32_t bit = uint32_t(cy) * waterMaskSide + uint32_t(cx);
    return (*body.mask)[bit / 32] >> (bit & 31) & 1;
  }
} // namespace

int main() {
  constexpr float metersPerUnit = .0254f;
  {
    // A lake around an island, and a pool above it.
    NativeResources resources;
    const auto lake = water(), pool = water();
    resources.addDraw(sheet(
        lake, -160, {{0, 0, 4000, 1000}, {0, 1000, 1000, 2000}, {2000, 1000, 4000, 2000}, {0, 2000, 4000, 4000}}));
    resources.addDraw(sheet(pool, 40, {{4200, 0, 4600, 300}}));
    resources.addDraw(sheet(std::make_shared<Material>(), 0, {{0, 0, 100, 100}})); // no water
    WaterBodies bodies;
    const float eye[3] = {500, 500, -100};
    const auto frame = bodies.update(resources, eye, 2, metersPerUnit);
    float height = 0;
    const float below[3] = {500, 500, -200}, above[3] = {500, 500, -100}, island[3] = {1500, 1500, -200},
                pooled[3] = {4300, 100, 0};
    require(bodies.surfaceOver(below, 100, height) && height == -160,
            "The surface over a place under water was not found");
    require(!bodies.surfaceOver(below, 30, height), "Water too far above counted");
    require(!bodies.surfaceOver(above, 100, height), "A place above the water was under it");
    require(!bodies.surfaceOver(island, 100, height), "There was water over an island");
    require(bodies.surfaceOver(pooled, 100, height) && height == 40, "The pool was not found");
    int found = 0;
    const WaterBody *big = nullptr;
    for (const auto &body : frame.bodies)
      if (body.generation) {
        ++found;
        if (body.height == -160)
          big = &body;
      }
    require(found == 2 && big, "The two bodies of water were not both found");
    require(covered(*big, 500, 500) && covered(*big, 500, 1000) && covered(*big, 3000, 3000),
            "Whole water was not covered, or a seam in it was a gap");
    require(!covered(*big, 1500, 1500) && !covered(*big, 4100, 500) && !covered(*big, -30, 500),
            "The mesh stood in where there is no water");
    require(std::fabs(big->uv[0][0] - .01f) < 1e-5f && std::fabs(big->uv[0][2] - 3) < 1e-2f &&
                std::fabs(big->uv[1][1] + .02f) < 1e-5f && std::fabs(big->uv[1][0]) < 1e-5f,
            "The surface's texture mapping was not carried over");
    int meshes = 0;
    for (const auto &draw : resources.draws())
      if (draw.water) {
        ++meshes;
        require(draw.traced() && !draw.rasterVisible && draw.classification == 1 && draw.bones &&
                    (draw.material == lake || draw.material == pool),
                "A water mesh was not drawn as its water");
      }
    require(meshes == 2, "A body of water had no mesh");
    // The same water next frame, further on: the same body, its mesh along.
    const uint64_t generation = big->generation;
    resources.finishFrame();
    const float further[3] = {900, 500, -100};
    const auto next = bodies.update(resources, further, 2, metersPerUnit, true);
    int sprays = 0;
    for (const auto &draw : resources.draws())
      if (draw.waterSpray) {
        ++sprays;
        require(draw.water && draw.traced() && draw.cameraOnly && draw.bones && !waterMaterial(*draw.material) &&
                    draw.material->texture && draw.surface->vertices.size() == waterDrops * 6 &&
                    draw.surface->indices.size() == waterDrops * 24,
                "The spray was not drawn as drops");
      }
    require(sprays == 2, "A body of water had no spray");
    bool kept = false;
    for (const auto &body : next.bodies)
      kept |= body.generation == generation && std::fabs(body.centre[0] - 900) <= .65f / metersPerUnit;
    require(kept, "A body of water was simulated anew as the camera moved");
  }
  {
    // The mesh is there while the camera may see the water: from its middle at
    // the origin, looking along x with 90 degrees each way (w = x, clip x = -y, clip y = z).
    const auto meshes = [&](float turned) {
      NativeResources resources;
      resources.addDraw(sheet(water(), -50, {{300, -200, 900, 200}}));
      WaterBodies bodies;
      const float eye[3] = {};
      const float clip[16] = {0, 0, 0, turned, -1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
      const auto frame = bodies.update(resources, eye, 2, metersPerUnit, true, clip);
      int count = 0, simulated = 0, seen = 0;
      for (const auto &draw : resources.draws())
        count += draw.water != 0;
      for (const auto &body : frame.bodies)
        simulated += body.generation != 0, seen += body.generation && body.seen;
      require(simulated == 1, "Water out of view was no longer simulated");
      require(seen == (count != 0), "Unseen water was not told");
      return count;
    };
    require(meshes(1) == 2, "Water in view had no mesh");
    require(meshes(-1) == 0, "Water behind the camera had a mesh");
  }
  {
    // Out of reach: nothing.
    NativeResources resources;
    resources.addDraw(sheet(water(), 0, {{0, 0, 100, 100}}));
    WaterBodies bodies;
    const float eye[3] = {20000, 0, 0};
    for (const auto &body : bodies.update(resources, eye, 2, metersPerUnit).bodies)
      require(!body.generation, "Water out of reach was simulated");
  }
  {
    // The mesh: whole (its area is its square's), and every vertex on a finer
    // ring's rim lies between the two of the coarser ring that it names.
    NativeResources resources;
    resources.addDraw(sheet(water(), 0, {{-100, -100, 100, 100}}));
    WaterBodies bodies;
    const float eye[3] = {};
    bodies.update(resources, eye, 2, 1);
    const Surface *mesh = nullptr;
    for (const auto &draw : resources.draws())
      if (draw.water)
        mesh = draw.surface.get();
    require(mesh, "No mesh");
    double area = 0;
    for (size_t t = 0; t < mesh->indices.size(); t += 3) {
      const auto &a = mesh->vertices[mesh->indices[t]].position, &b = mesh->vertices[mesh->indices[t + 1]].position,
                 &c = mesh->vertices[mesh->indices[t + 2]].position;
      const double twice = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
      require(twice > 0, "A triangle of the mesh was turned or empty");
      area += twice / 2;
    }
    require(std::fabs(area - 4. * waterMeshReach * waterMeshReach) < 1, "The rings overlapped or left a gap");
    const auto key = [](float x, float y) {
      return std::pair<long, long>(std::lround(x * 1000), std::lround(y * 1000));
    };
    std::map<std::pair<long, long>, int> rings; // each ring's own vertices, by the coarsest
    for (const auto &v : mesh->vertices)
      if (v.normal[2] == std::floor(v.normal[2]))
        rings[key(v.position[0], v.position[1])] |= 1 << int(v.normal[2]);
    int rims = 0;
    for (const auto &v : mesh->vertices) {
      if (v.normal[2] == std::floor(v.normal[2]))
        continue;
      ++rims;
      const int coarser = int(v.normal[2]) + 1;
      const float ax = v.normal[0], ay = v.normal[1], bx = v.uv[0], by = v.uv[1];
      require(std::fabs(ax * by - ay * bx) < 1e-6f && ax * bx + ay * by <= 1e-9f,
              "A rim vertex was not between its two");
      require((rings[key(v.position[0] + ax, v.position[1] + ay)] >> coarser & 1) &&
                  (rings[key(v.position[0] + bx, v.position[1] + by)] >> coarser & 1),
              "A rim vertex named one the coarser ring does not have");
    }
    require(rims == int(waterRings - 1) * int(waterRingCells) * 4, "Rim vertices were missing");
  }
  std::puts("water bodies ok");
}
