// The Flow volume's CPU side (physics/flow_volume.h): leaves to boxes of
// cells, coarsening, glows, halves, the cells' light and refusing what is no
// NanoVDB; and the scene around an explosion (physics/flow_scene.h).
#include "physics/flow_scene.h"
#include "physics/flow_volume.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approx(float a, float b, float tolerance) { return std::abs(a - b) <= tolerance; }
  remix::physics::FlowLeaf leaf(int x, int y, int z, float smoke, float temperature) {
    remix::physics::FlowLeaf l;
    l.origin[0] = x, l.origin[1] = y, l.origin[2] = z;
    for (int n = 0; n < 512; ++n)
      l.smoke[n] = smoke, l.temperature[n] = temperature;
    return l;
  }
  float cellSmoke(const remix::scene::FlowVolume &v, size_t box, uint32_t x, uint32_t y, uint32_t z) {
    const auto &b = v.boxes[box];
    const size_t at = b.offset + (size_t(z) * b.dims[1] + y) * b.dims[0] + x;
    return remix::physics::fromHalf(uint16_t(v.cells[at * remix::scene::flowCellWords] & 0xffff));
  }
  // The cell's light word: (sun, sky, fire) transmittances / fraction.
  void cellLight(const remix::scene::FlowVolume &v, size_t box, uint32_t x, uint32_t y, uint32_t z, float out[3]) {
    const auto &b = v.boxes[box];
    const size_t at = b.offset + (size_t(z) * b.dims[1] + y) * b.dims[0] + x;
    const uint32_t w = v.cells[at * remix::scene::flowCellWords + 1];
    out[0] = float(w & 1023) / 1023, out[1] = float((w >> 10) & 1023) / 1023, out[2] = float(w >> 20) / 4095;
  }
} // namespace

int main() {
  using namespace remix::physics;
  {
    // Halves.
    const float values[] = {0, 1, .5f, 1e-3f, 2.f, 65504.f, 1e-6f};
    for (float v : values)
      require(approx(fromHalf(toHalf(v)), v, std::abs(v) * 1e-3f + 1e-7f), "A half did not round-trip");
    require(fromHalf(toHalf(1e9f)) == 65504.f, "A large value did not clamp to the largest half");
  }
  {
    // Nothing: no boxes.
    FlowLeaves leaves;
    leaves.leaves.push_back(leaf(0, 0, 0, 0, 0));
    require(buildFlowVolume(leaves, {}).boxes.empty(), "An empty leaf made a box");
  }
  {
    // Two touching leaves become one box, a far one its own; positions follow the cell size and offset.
    FlowLeaves leaves;
    leaves.cellSize = .5f;
    leaves.offset[0] = 100;
    leaves.leaves.push_back(leaf(0, 0, 0, 1, 0));
    leaves.leaves.push_back(leaf(8, 0, 0, 2, 0));
    leaves.leaves.push_back(leaf(800, 0, 0, 3, 0));
    const auto v = buildFlowVolume(leaves, {});
    require(v.boxes.size() == 2, "Touching leaves were not grouped apart from a far one");
    const auto &a = v.boxes[0];
    require(a.dims[0] == 16 && a.dims[1] == 8 && a.dims[2] == 8, "The grouped box had the wrong cells");
    require(approx(a.min[0], 100, 1e-4f) && approx(a.max[0], 108, 1e-4f) && approx(a.max[1], 4, 1e-4f),
            "The box was not placed by cell size and offset");
    require(approx(cellSmoke(v, 0, 3, 2, 1), 1, 1e-3f) && approx(cellSmoke(v, 0, 12, 7, 7), 2, 1e-3f),
            "Cells did not keep their leaf's smoke");
    require(approx(cellSmoke(v, 1, 0, 0, 0), 3, 1e-3f) && v.boxes[1].offset == 16 * 8 * 8,
            "The second box's cells were wrong");
  }
  {
    // A box past maxCells is coarsened by 2, averaging (empty space counts as empty).
    FlowLeaves leaves;
    leaves.leaves.push_back(leaf(0, 0, 0, 1, 0));
    leaves.leaves.push_back(leaf(8, 8, 8, 1, 0)); // diagonal: the box is 16^3, half of it empty
    FlowVolumeLimits limits;
    limits.maxCells = 1000;
    const auto v = buildFlowVolume(leaves, limits);
    require(v.boxes.size() == 1 && v.boxes[0].dims[0] == 8, "The box was not coarsened to 8^3");
    require(approx(cellSmoke(v, 0, 0, 0, 0), 1, 1e-3f), "A full coarse cell was not averaged");
    require(approx(v.boxes[0].max[0], 16, 1e-4f), "Coarsening moved the box's bounds");
  }
  {
    // More clusters than slots merge to flowVolumeSlots; boxes never overlap.
    FlowLeaves leaves;
    for (int i = 0; i < 12; ++i)
      leaves.leaves.push_back(leaf(i * 64, 0, 0, 1, 0));
    const auto v = buildFlowVolume(leaves, {});
    require(v.boxes.size() == remix::scene::flowVolumeSlots, "Clusters were not merged to the slots");
    for (size_t i = 0; i < v.boxes.size(); ++i)
      for (size_t j = i + 1; j < v.boxes.size(); ++j) {
        const auto &a = v.boxes[i], &b = v.boxes[j];
        const bool apart = a.max[0] <= b.min[0] || b.max[0] <= a.min[0] || a.max[1] <= b.min[1] ||
                           b.max[1] <= a.min[1] || a.max[2] <= b.min[2] || b.max[2] <= a.min[2];
        require(apart, "Two boxes overlapped");
      }
  }
  {
    // Glow: a hot leaf's centre and power; a cold one gives none.
    FlowLeaves leaves;
    leaves.leaves.push_back(leaf(0, 0, 0, 0, 2));
    FlowVolumeLimits limits;
    const auto v = buildFlowVolume(leaves, limits);
    require(v.glows.size() == 1, "No glow for a box");
    const auto &g = v.glows[0];
    require(approx(g.centre[0], 4, 1e-3f) && approx(g.centre[2], 4, 1e-3f), "The glow was not at the fire's centre");
    const auto table = remix::scene::flowEmissionTable(limits.emission);
    require(approx(g.power[0], table.back()[0] * 512, table.back()[0] * 512 * 1e-3f),
            "The glow's power was not the emission over the volume");
    require(g.radius > 3.5f && g.radius < 4.5f, "The glow's spread was wrong");
    leaves.leaves[0] = leaf(0, 0, 0, 1, 0);
    require(buildFlowVolume(leaves, limits).glows[0].power[0] == 0, "Cold smoke glowed");
  }
  {
    // What is no NanoVDB is refused.
    FlowLeaves leaves;
    require(!decodeNanoVdb(nullptr, 0, false, 100, leaves), "A null buffer was decoded");
    std::vector<uint32_t> junk(4096, 0xdeadbeef);
    require(!decodeNanoVdb(reinterpret_cast<const uint8_t *>(junk.data()), junk.size() * 4, false, 100, leaves),
            "Junk was decoded");
    require(leaves.leaves.empty(), "A refused buffer left leaves");
  }
  {
    // The light's sweep: depth grows away from the light, a diagonal's path longer.
    const uint32_t dims[3] = {4, 1, 1};
    const std::vector<float> ones(4, 1.f);
    const float plusX[3] = {1, 0, 0}, minusX[3] = {-1, 0, 0};
    auto d = sweepDepth(ones, dims, plusX);
    require(approx(d[3], 1, 1e-5f) && approx(d[0], 4, 1e-5f), "The sweep did not start at the light's side");
    d = sweepDepth(ones, dims, minusX);
    require(approx(d[0], 1, 1e-5f) && approx(d[3], 4, 1e-5f), "The sweep from below x was wrong");
    const uint32_t square[3] = {4, 1, 4};
    const float diagonal[3] = {.70710678f, 0, .70710678f};
    d = sweepDepth(std::vector<float>(16, 1.f), square, diagonal);
    require(approx(d[(3 * 1 + 0) * 4 + 3], std::sqrt(2.f), 1e-4f), "A diagonal cell's depth was not its path");
    require(d[0] > d[(3 * 1 + 0) * 4 + 3], "The far corner was not the deepest");
  }
  {
    // A box of smoke lit from above: darker at its bottom, the sky likewise;
    // a fire lights the cells nearest it most.
    FlowLeaves leaves;
    leaves.cellSize = 1;
    leaves.leaves.push_back(leaf(0, 0, 0, 1, 0));
    FlowVolumeLimits limits;
    limits.toSun[0] = 0, limits.toSun[1] = 0, limits.toSun[2] = 1;
    limits.upAxis = 2;
    limits.smokeDensity = .5f;
    const auto v = buildFlowVolume(leaves, limits);
    require(v.boxes.size() == 1, "The lit box was not built");
    float top[3], bottom[3];
    cellLight(v, 0, 4, 4, 7, top);
    cellLight(v, 0, 4, 4, 0, bottom);
    require(top[0] > .7f && bottom[0] < top[0] * .2f, "The sun did not dim through the smoke");
    require(approx(top[1], top[0], 1e-2f), "The sky (from above here) did not match the sun from above");
    require(top[2] == 0 && v.boxes[0].fireScale == 0, "Cold smoke was lit by fire");
    leaves.leaves[0] = leaf(0, 0, 0, .2f, 2);
    const auto hot = buildFlowVolume(leaves, limits);
    float centre[3], corner[3];
    cellLight(hot, 0, 4, 4, 4, centre);
    cellLight(hot, 0, 0, 0, 0, corner);
    require(hot.boxes[0].fireScale > 0 && centre[2] > corner[2], "The fire did not light its middle most");
  }
  {
    // The scene: a floor quad (two triangles) at z 0 from -10 to 10, and a far wall.
    const float positions[] = {-10, -10, 0, 10, -10, 0, 10, 10, 0, -10, 10, 0, 50, 0, 0, 50, 1, 0, 50, 0, 1};
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3, 4, 5, 6};
    float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    FlowBounds region;
    region.min[0] = region.min[1] = -2, region.min[2] = -1;
    region.max[0] = region.max[1] = 2, region.max[2] = 3;
    FlowTriangles triangles;
    require(cropTriangles(positions, 3, 7, indices, 9, 0, identity, region, triangles, 100) && triangles.count() == 2,
            "The floor was not kept and the far wall dropped");
    const float origin[3] = {0, 0, 1.5f}, down[3] = {0, 0, -1}, up[3] = {0, 0, 1};
    require(approx(castRay(triangles, origin, down, 5), 1.5f, 1e-4f), "The ground was not found below");
    require(castRay(triangles, origin, down, 1) < 0, "Ground past the reach was found");
    require(castRay(triangles, origin, up, 5) < 0, "Ground was found above");
    FlowTriangles one;
    require(!cropTriangles(positions, 3, 7, indices, 9, 0, identity, region, one, 1) && one.count() == 1,
            "The limit did not cut the list short");
    // Moved up by 10: the floor leaves the region.
    float raised[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 10, 1};
    FlowTriangles none;
    cropTriangles(positions, 3, 7, indices, 9, 0, raised, region, none, 100);
    require(none.count() == 0, "A transformed floor out of reach was kept");
    FlowBounds local;
    local.max[0] = local.max[1] = local.max[2] = 1;
    const auto moved = transformBounds(local, raised);
    require(approx(moved.min[2], 10, 1e-5f) && approx(moved.max[2], 11, 1e-5f), "Bounds did not follow the model");
  }
  {
    // Two simulations' volumes as one: b's boxes after a's, their cells moved.
    FlowLeaves one, two;
    one.leaves.push_back(leaf(0, 0, 0, 1, 0));
    two.leaves.push_back(leaf(80, 0, 0, 2, 1));
    FlowVolumeLimits hot;
    hot.temperatureScale = .5f;
    const auto a = std::make_shared<remix::scene::FlowVolume>(buildFlowVolume(one, {}));
    const auto b = std::make_shared<remix::scene::FlowVolume>(buildFlowVolume(two, hot));
    require(joinFlowVolumes(a, nullptr) == a && joinFlowVolumes(nullptr, b) == b, "A lone volume was not itself");
    const auto both = joinFlowVolumes(a, b);
    require(both->boxes.size() == 2 && both->glows.size() == 2 && both->boxes[1].offset == 512,
            "Volumes were not joined");
    require(approx(cellSmoke(*both, 0, 1, 1, 1), 1, 1e-3f) && approx(cellSmoke(*both, 1, 7, 7, 7), 2, 1e-3f),
            "A joined volume's cells were not its own");
    require(approx(fromHalf(uint16_t(b->cells[0] >> 16)), .5f, 1e-3f), "The temperature was not scaled");
    // The boxes a volume may have.
    FlowLeaves many;
    for (int i = 0; i < 6; ++i)
      many.leaves.push_back(leaf(i * 80, 0, 0, 1, 0));
    FlowVolumeLimits few;
    few.maxBoxes = 2;
    require(buildFlowVolume(many, few).boxes.size() == 2, "The box limit was not kept");
  }
  {
    // Two simulations build at once (each on a thread of its own).
    FlowLeaves big;
    for (int i = 0; i < 64; ++i)
      big.leaves.push_back(leaf((i % 4) * 8, (i / 4 % 4) * 8, (i / 16) * 8, .5f, 1));
    const auto expected = buildFlowVolume(big, {}).cells;
    bool same[2] = {true, true};
    auto build = [&](int k) {
      for (int i = 0; i < 100; ++i)
        same[k] &= buildFlowVolume(big, {}).cells == expected;
    };
    std::thread other(build, 1);
    build(0);
    other.join();
    require(same[0] && same[1], "Two builds at once disturbed each other");
  }
  std::puts("flow volume ok");
}
