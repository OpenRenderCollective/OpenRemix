// The Flow volume's CPU side (physics/flow_volume.h): Flow's bricks to boxes
// and their maps, glows and refusing what is cut short; and the
// scene around an explosion (physics/flow_scene.h).
#include "physics/flow_scene.h"
#include "physics/flow_movers.h"
#include "physics/flow_volume.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {
  using remix::scene::FlowVolume;
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approx(float a, float b, float tolerance) { return std::abs(a - b) <= tolerance; }
  // A readback as Flow lays it out (NvFlowBrickExportParams.h).
  struct Readback {
    std::vector<uint32_t> words = std::vector<uint32_t>(16, 0);
    // A brick at (x, y, z), in bricks, every cell at its largest.
    Readback &brick(int x, int y, int z, float smoke, float temperature) {
      ++words[0];
      words.push_back((uint32_t(x) & 0xffff) | uint32_t(y) << 16);
      words.push_back(uint32_t(z) & 0xffff);
      uint32_t bits;
      std::memcpy(&bits, &smoke, 4), words.push_back(bits);
      std::memcpy(&bits, &temperature, 4), words.push_back(bits);
      words.insert(words.end(), 512, (smoke > 0 ? 1023u : 0) | (temperature > 0 ? 255u : 0) << 10 | 0xfffc0000u);
      return *this;
    }
    FlowVolume build(const remix::physics::FlowVolumeLimits &limits = {}, float cellSize = 1) const {
      FlowVolume v;
      const auto records = remix::physics::flowBrickRecords(words.data(), words.size(), limits.temperatureContrast,
                                                            limits.emission.temperatureMax);
      require(remix::physics::buildFlowVolume(records.data(), records.size(), cellSize, limits, v),
              "A whole readback was refused");
      return v;
    }
  };
  uint32_t map(const FlowVolume &v, size_t box, uint32_t x, uint32_t y, uint32_t z) {
    const auto &b = v.boxes[box];
    return v.cells[b.offset + (z * b.dims[1] + y) * b.dims[0] + x];
  }
  // Which brick a place leads to.
  uint32_t at(const FlowVolume &v, size_t box, uint32_t x, uint32_t y, uint32_t z) {
    return map(v, box, x, y, z) - remix::scene::flowBrickFirst;
  }
} // namespace

int main() {
  using namespace remix::physics;
  using namespace remix::scene;
  require(Readback{}.build().boxes.empty(), "An empty readback made a box");
  {
    // Touching bricks become one box, a far one its own; negative places too.
    const auto v = Readback{}.brick(-1, 0, 0, 1, 0).brick(0, 0, 0, 2, 0).brick(100, 0, 0, 3, 0).build({}, .5f);
    require(v.boxes.size() == 2, "Touching bricks were not grouped apart from a far one");
    const auto &a = v.boxes[0];
    require(a.dims[0] == 2 && a.dims[1] == 1 && a.dims[2] == 1, "The grouped box had the wrong bricks");
    require(approx(a.min[0], -4, 1e-4f) && approx(a.max[0], 4, 1e-4f) && approx(a.max[1], 4, 1e-4f),
            "The box was not placed by cell size");
    require(at(v, 0, 0, 0, 0) == 0 && at(v, 0, 1, 0, 0) == 1 && at(v, 1, 0, 0, 0) == 2,
            "The map did not lead to each brick");
    require(a.offset == flowMapPrefix && v.boxes[1].offset == 2 * flowMapPrefix + 2,
            "A map has no room for its address");
    require(approx(a.meanSmoke, 1.5f, 1e-4f), "The mean smoke was wrong");
    require(map(v, 1, 0, 0, 0) > flowBrickNear, "A lone brick's place read as an empty one's");
  }
  {
    // Bricks that touch at a corner only, and one two away on a diagonal: the
    // empty ones beside a brick are near, the others far.
    FlowVolumeLimits one;
    one.maxBoxes = 1;
    const auto v = Readback{}.brick(0, 0, 0, 1, 0).brick(4, 0, 0, 1, 0).build(one);
    require(v.boxes.size() == 1 && v.boxes[0].dims[0] == 5, "The box limit did not merge the groups");
    require(map(v, 0, 1, 0, 0) == flowBrickNear && map(v, 0, 3, 0, 0) == flowBrickNear &&
                map(v, 0, 2, 0, 0) == flowBrickFar,
            "Empty bricks were not told apart by their neighbours");
    FlowVolumeLimits little = one;
    little.maxBoxBricks = 4;
    require(Readback{}.brick(0, 0, 0, 1, 0).brick(4, 0, 0, 1, 0).build(little).boxes.empty(),
            "A box past its bricks was kept");
  }
  {
    // More groups than slots merge to flowVolumeSlots; boxes never overlap.
    Readback many;
    for (int i = 0; i < 12; ++i)
      many.brick(i * 8, 0, 0, 1, 0);
    const auto v = many.build();
    require(v.boxes.size() == flowVolumeSlots, "Groups were not merged to the slots");
    for (size_t i = 0; i < v.boxes.size(); ++i)
      for (size_t j = i + 1; j < v.boxes.size(); ++j)
        require(v.boxes[i].max[0] <= v.boxes[j].min[0] || v.boxes[j].max[0] <= v.boxes[i].min[0],
                "Two boxes overlapped");
  }
  {
    // Glow: a hot brick's centre and power; a cold one gives none.
    FlowVolumeLimits limits;
    const auto v = Readback{}.brick(0, 0, 0, 0, 2).build(limits);
    require(v.glows.size() == 1, "No glow for a box");
    const auto &g = v.glows[0];
    require(approx(g.centre[0], 4, 1e-3f) && approx(g.centre[2], 4, 1e-3f), "The glow was not at the fire's centre");
    const auto table = flowEmissionTable(limits.emission);
    require(approx(g.power[0], table.back()[0] * 512, table.back()[0] * 512 * 1e-3f),
            "The glow's power was not the emission over the volume");
    require(g.radius > 3.5f && g.radius < 4.5f, "The glow's spread was wrong");
    require(Readback{}.brick(0, 0, 0, 1, 0).build(limits).glows[0].power[0] == 0, "Cold smoke glowed");
    // Between two entries of the table, their mean.
    const float step = limits.emission.temperatureMax / 15;
    const auto between = Readback{}.brick(0, 0, 0, 1, 10.5f * step).build(limits);
    require(approx(between.glows[0].power[0], (table[10][0] + table[11][0]) * 256, table[11][0] * 512 * 1e-2f),
            "A brick's histogram lost its light");
    // The power the cells are still to be taken to.
    limits.temperatureContrast = 2;
    require(Readback{}.brick(0, 0, 0, 1, .5f).build(limits).boxes[0].contrast == 2, "The contrast was lost");
  }
  {
    // A readback that is cut short, or none.
    FlowVolume v;
    require(!buildFlowVolume(nullptr, 0, 1, {}, v), "A null readback was taken");
    Readback cut;
    cut.brick(0, 0, 0, 1, 0).brick(1, 0, 0, 1, 0);
    const auto records = flowBrickRecords(cut.words.data(), cut.words.size(), 1, 2);
    auto crowded = records;
    crowded[1] = 1; // room for one of the two
    require(!buildFlowVolume(crowded.data(), crowded.size(), 1, {}, v),
            "Bricks their buffer had no room for were taken");
    require(!buildFlowVolume(records.data(), records.size() - 1, 1, {}, v) && v.boxes.empty(),
            "A readback cut short was taken");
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
    // When fewer steps will do. The camera is at the origin and looks along
    // +x, 90 degrees each way: clip x is -y, clip y is z, w is x.
    float clip[16] = {};
    clip[3] = 1, clip[4] = -1, clip[9] = 1;
    const float eye[3] = {0, 0, 0};
    remix::scene::PhysicsFrame frame;
    require(flowCalm(frame, eye, clip, 30), "A frame of nothing was lively");
    remix::scene::Explosion e;
    e.position[0] = 10, e.radius = 1;
    frame.explosions = {e};
    require(!flowCalm(frame, eye, clip, 30), "A new explosion in view was calm");
    require(flowCalm(frame, eye, clip, 5) && !flowCalm(frame, eye, clip, 8), "The distance is not to its smoke");
    frame.explosions[0].age = 4;
    require(flowCalm(frame, eye, clip, 30), "Old smoke was lively");
    frame.explosions[0].age = 0, frame.explosions[0].position[0] = -10;
    require(flowCalm(frame, eye, clip, 30), "An explosion behind the camera was lively");
    require(!flowCalm(frame, eye, nullptr, 30), "Without a camera something was out of sight");
    frame.explosions[0].position[0] = 10, frame.explosions[0].position[1] = 20;
    require(flowCalm(frame, eye, clip, 30), "An explosion beside the view was lively");
    frame.explosions[0].position[1] = 12;
    require(!flowCalm(frame, eye, clip, 30), "One whose smoke reaches the view was calm");
    frame.explosions.clear();
    remix::scene::SourceGroup fire;
    fire.min[0] = 9, fire.max[0] = 10;
    frame.groups = {fire};
    require(!flowCalm(frame, eye, clip, 30), "A burning fire was calm");
    frame.groups[0].idle = 2;
    require(flowCalm(frame, eye, clip, 30), "A fire that is out was lively");
  }
  {
    // The room a fire takes, and cells that hold it.
    std::vector<remix::scene::VolumeSource> fire(1);
    fire[0].radius = 10;
    const float one = flowRoom(fire, .0254f, 2, 1, .25f, 2);
    require(one > 1.5f && one < 6, "A campfire's room was wrong");
    fire.push_back(fire[0]);
    require(approx(flowRoom(fire, .0254f, 2, 1, .25f, 2), one, 1e-4f), "Flames in one place took twice the room");
    require(flowCells(one, .02f, 1024, 0) == .02f, "A campfire's cells were coarse");
    fire.clear();
    for (int i = 0; i < 48; ++i) {
      remix::scene::VolumeSource s;
      s.position[0] = float(i % 8) * 40, s.position[1] = float(i / 8) * 40, s.radius = 20;
      fire.push_back(s);
    }
    const float pyre = flowRoom(fire, .0254f, 2, 1, .25f, 2), cells = flowCells(pyre, .02f, 1024, 0);
    require(pyre > 100 && pyre < 260 && cells > .03f && cells < .06f, "A pyre's cells were wrong");
    require(flowCells(pyre * .8f, .02f, 1024, cells) == cells &&
                flowCells(pyre * 1.05f, .02f, 1024, cells * 1.25f) == cells * 1.25f,
            "The cells changed with a flicker");
    double crowded = 0;
    require(flowKeptCells(.04f, .02f, 300, 1024, 1, crowded) == .02f && crowded == 0, "A fireball started the fires anew");
    require(flowKeptCells(.04f, .02f, 1000, 1024, 1, crowded) == .02f, "Coarser cells came at once");
    require(flowKeptCells(.04f, .02f, 1000, 1024, 1, crowded) == .04f, "A full grid kept its cells");
    require(flowKeptCells(.02f, .04f, 10, 1024, 1, crowded) == .02f && flowKeptCells(.04f, 0, 0, 1024, 1, crowded) == .04f,
            "Cells were not free to change");
    require(flowCells(one, .02f, 1024, cells) == .02f && flowCells(1e9f, .02f, 1024, 0) <= .0801f,
            "The cells stayed coarse");
  }
  {
    // Smoke fades sooner in a full grid, but never all at once: the vapour's
    // reached a share of 1 at 495 of its 768 blocks, and a column of smoke
    // started over every few seconds.
    require(approx(flowFadeShare(.75f, 0), .75f, 1e-6f), "Smoke with room to spare faded at another pace");
    float last = 0;
    for (int i = 0; i <= 100; ++i) {
      const float share = flowFadeShare(.75f, float(i) / 100);
      require(share >= last && share < .97f, "A full grid lost its smoke at once");
      last = share;
    }
    require(last > .9f && flowFadeShare(5, 1) < 1, "A full grid kept its smoke, or a high fade took all");
  }
  {
    // A thing thrown through a plume: the sources in its way hold back, then
    // come again little by little; those beside it, and one who strolls, do not.
    FlowWakes wakes;
    const float at[3] = {0, 0, 100}, beside[3] = {0, 0, 400}, fast[3] = {700, 0, 0}, slow[3] = {30, 0, 0};
    wakes.step(1 / 60., .0254f);
    require(wakes.left(at, 40) == 1 && wakes.stirred() == 0, "Smoke at rest was stirred");
    wakes.add(at, slow, 80);
    require(wakes.left(at, 40) == 1, "A slow thing held a source back");
    wakes.add(at, fast, 80);
    require(wakes.left(at, 40) < .01f && wakes.left(beside, 40) == 1 && wakes.stirred() > .9f, "A thrown thing left no wake");
    require(wakes.left(at, 400) > .9f, "Something small held a large source back");
    float last = wakes.left(at, 40);
    for (int i = 0; i < 200; ++i) {
      wakes.step(1 / 60., .0254f);
      const float left = wakes.left(at, 40);
      require(left >= last && left - last < .02f, "A source came back at once");
      require(i != 30 || left < .1f, "A wake filled again in half a second");
      last = left;
    }
    require(last == 1 && wakes.stirred() == 0, "A wake stayed");
  }
  {
    // What moves pushes: a pole as balls along it, a body as one a bone.
    FlowBounds pole;
    pole.min[0] = -40, pole.max[0] = 40, pole.min[1] = pole.min[2] = -4, pole.max[1] = pole.max[2] = 4;
    const auto rod = rigidBody(pole);
    require(rod.balls.size() == 4 && rod.balls[0].centre[0] < -30 && rod.balls[3].centre[0] > 30,
            "A pole was no row of balls");
    float still[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, moved[16];
    std::copy_n(still, 16, moved);
    moved[13] = 1; // 1 unit in 10 ms, 0.0254 m each: 2.5 m/s
    FlowMovers movers;
    const auto frame = [&](const float *model) {
      movers.begin(.01, .0254f);
      movers.add(5, rod, model, nullptr, 0);
      return movers.end(8);
    };
    require(frame(still).empty() && frame(still).empty(), "A thing at rest pushed");
    const auto pushing = frame(moved);
    require(pushing.size() == 4 && pushing[0].velocity[1] > 15 && approx(pushing[0].velocity[0], 0, 1e-3f),
            "A moving thing did not push");
    moved[13] = 4000;
    require(frame(moved).empty(), "A thing put elsewhere pushed");
    // Two bones, of which one moves.
    std::vector<float> places, weights;
    std::vector<uint32_t> bones;
    for (int i = 0; i < 40; ++i) {
      places.insert(places.end(), {float(i % 5), float(i / 5 % 4), i < 20 ? 0.f : 60.f});
      weights.push_back(1), bones.push_back(i < 20 ? 0 : 1);
    }
    const auto person = skinnedBody(places.data(), 3, 40, weights.data(), bones.data(), 1);
    require(person.balls.size() == 2 && person.balls[1].centre[2] > 50, "A body's bones were not told apart");
    float pose[32];
    std::copy_n(still, 16, pose), std::copy_n(still, 16, pose + 16);
    const auto walk = [&] {
      movers.begin(.01, .0254f);
      movers.add(6, person, still, pose, 2);
      return movers.end(8);
    };
    walk();
    pose[16 + 12] = 1;
    const auto limb = walk();
    require(limb.size() == 1 && limb[0].position[2] > 50, "The bone at rest pushed, or the other did not");
  }
  std::puts("flow volume ok");
}
