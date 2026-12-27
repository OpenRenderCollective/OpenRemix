// Physics effects' registry (scene/physics.h): validation, lifetimes,
// budgets, statistics, volume sources and their groups, and the emission
// table.
#include "scene/physics.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approx(double a, double b, double tolerance = 1e-5) { return std::abs(a - b) <= tolerance; }

  remixapi_ExplosionInfoEXT plain() {
    remixapi_ExplosionInfoEXT info{};
    info.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
    info.position = {10, 20, 30};
    info.radius = 2;
    info.energy = 1;
    info.duration = .2f;
    info.smoke = 1;
    return info;
  }
  remixapi_VolumeSourceEXT source(float x, uint64_t group) {
    remixapi_VolumeSourceEXT v{};
    v.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT;
    v.flags = REMIXAPI_VOLUME_SOURCE_SMOKE_EXT;
    v.position = {x, 0, 0};
    v.radius = 1;
    v.density = 1;
    v.group = group;
    return v;
  }
  remix::scene::PhysicsRegistry::PublishSettings step(double seconds, float linger = 1) {
    remix::scene::PhysicsRegistry::PublishSettings s;
    s.seconds = seconds;
    s.linger = linger;
    s.maxExplosions = 4;
    return s;
  }
} // namespace

int main() {
  using namespace remix::scene;
  {
    // Validation.
    const auto info = plain();
    require(!validateExplosion(info), "A plain explosion was rejected");
    auto bad = info;
    bad.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    require(validateExplosion(bad), "A wrong sType was accepted");
    bad = info, bad.radius = 0;
    require(validateExplosion(bad), "A zero radius was accepted");
    bad = info, bad.energy = 20;
    require(validateExplosion(bad), "Energy above 10 was accepted");
    bad = info, bad.duration = 5;
    require(validateExplosion(bad), "A duration above 2 s was accepted");
    bad = info, bad.smoke = -1;
    require(validateExplosion(bad), "Negative smoke was accepted");
    bad = info, bad.flags = 0x80;
    require(validateExplosion(bad), "An unknown flag was accepted");
    bad = info, bad.position.y = std::numeric_limits<float>::quiet_NaN();
    require(validateExplosion(bad), "A NaN position was accepted");
    auto zero = info;
    zero.duration = 0;
    require(!validateExplosion(zero), "A zero (default) duration was rejected");
  }
  {
    // Lifetime: emitting for its duration, then lingering, then gone.
    PhysicsRegistry registry;
    remixapi_ExplosionHandleEXT handle = 0;
    require(registry.create(plain(), &handle) == REMIXAPI_ERROR_CODE_SUCCESS && handle, "Create failed");
    auto frame = registry.publish(step(.016));
    require(frame.explosions.size() == 1, "A new explosion was not published");
    require(frame.explosions[0].age == 0 && frame.explosions[0].emitting && frame.explosions[0].started,
            "A new explosion did not start at age 0, emitting");
    require(approx(frame.explosions[0].position[1], 20) && approx(frame.explosions[0].radius, 2), "Fields were lost");
    frame = registry.publish(step(.1));
    require(frame.explosions.size() == 1 && !frame.explosions[0].started && approx(frame.explosions[0].age, .1),
            "The explosion did not age");
    require(frame.explosions[0].emitting, "The explosion stopped before its duration");
    frame = registry.publish(step(.15));
    require(frame.explosions.size() == 1 && !frame.explosions[0].emitting, "The source ran past its duration");
    frame = registry.publish(step(.5));
    require(frame.explosions.size() == 1, "The smoke did not linger");
    frame = registry.publish(step(1));
    require(frame.explosions.empty(), "The explosion outlived duration + linger");
    const auto stats = registry.statistics();
    require(stats.requested == 1 && stats.dropped == 0 && stats.explosions == 0, "Statistics were wrong");
    require(stats.structSize == sizeof(stats), "structSize was not set");
  }
  {
    // A default duration, NO_SMOKE, and a destroyed source.
    PhysicsRegistry registry;
    auto info = plain();
    info.duration = 0;
    info.flags = REMIXAPI_EXPLOSION_NO_SMOKE_EXT;
    remixapi_ExplosionHandleEXT handle = 0;
    registry.create(info, &handle);
    auto frame = registry.publish(step(0));
    require(approx(frame.explosions[0].duration, .15f), "A zero duration did not default to 0.15 s");
    require(frame.explosions[0].smoke == 0, "NO_SMOKE kept the smoke");
    registry.destroy(handle);
    frame = registry.publish(step(.05));
    require(frame.explosions.size() == 1 && !frame.explosions[0].emitting, "A destroyed source still emitted");
    require(registry.create(info, nullptr) == REMIXAPI_ERROR_CODE_SUCCESS, "A null handle out was refused");
    auto bad = plain();
    bad.radius = -1;
    require(registry.create(bad, &handle) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "An invalid explosion was taken");
  }
  {
    // The budget drops the oldest; disabled frames publish none but still age.
    PhysicsRegistry registry;
    registry.publish(step(0)); // sets the budget (4)
    remixapi_ExplosionHandleEXT handles[6] = {};
    for (auto &h : handles)
      registry.create(plain(), &h);
    auto frame = registry.publish(step(0));
    require(frame.explosions.size() == 4, "The budget was not kept");
    require(frame.explosions[0].handle == handles[2], "The oldest were not the ones dropped");
    require(registry.statistics().dropped == 2, "Drops were not counted");
    auto off = step(.5);
    off.enabled = false;
    frame = registry.publish(off);
    require(frame.explosions.empty() && !frame.enabled, "A disabled frame published explosions");
    frame = registry.publish(step(1));
    require(frame.explosions.empty(), "Explosions did not age while disabled");
    registry.reset();
    require(registry.statistics().requested == 0, "Reset kept statistics");
  }
  {
    // Capabilities.
    PhysicsRegistry registry;
    registry.setCapabilities(REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT, 500);
    const auto caps = registry.capabilities();
    require(caps.sType == REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT, "Capabilities' sType was not set");
    require(caps.flags == REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT && caps.maxExplosions == maxExplosionsLimit,
            "Capabilities were not clamped and kept");
  }
  {
    // The UI's test request is taken once.
    PhysicsRegistry registry;
    PhysicsRegistry::TestRequest test;
    require(!registry.takeTestRequest(test), "A test was taken before one was asked for");
    registry.requestTest({3, 10, 1});
    require(registry.takeTestRequest(test) && test.energy == 3 && test.distanceMeters == 10, "The test was lost");
    require(!registry.takeTestRequest(test), "A test was taken twice");
  }
  {
    // The emission table: dark to the ignition, rising, the top at about scale.
    FlowEmission emission;
    const auto table = flowEmissionTable(emission);
    require(table[0][0] == 0 && table[0][1] == 0 && table[0][2] == 0, "The coldest entry emitted");
    require(approx(table.back()[3], emission.temperatureMax), "The table did not end at temperatureMax");
    float previous = -1;
    for (const auto &e : table) {
      const float luminance = e[0] * .2126f + e[1] * .7152f + e[2] * .0722f;
      require(luminance >= previous - 1e-6f, "Emission fell with temperature");
      previous = luminance;
    }
    require(table.back()[0] > table.back()[2], "The hottest fire was not warm (red above blue)");
    const auto middle = flowEmissionAt(table, emission.temperatureMax, (table[7][3] + table[8][3]) / 2);
    require(approx(middle[0], (table[7][0] + table[8][0]) / 2, 1e-3), "flowEmissionAt did not interpolate");
    const auto above = flowEmissionAt(table, emission.temperatureMax, 100);
    require(approx(above[0], table.back()[0]), "flowEmissionAt did not clamp");
  }
  {
    // Volume sources: validated, one frame each, groups kept for the linger
    // time with the bounds of what they covered; the budget drops the rest.
    auto good = source(0, 7);
    require(!validateVolumeSource(good), "A plain source was rejected");
    auto bad = good;
    bad.flags = 0;
    require(validateVolumeSource(bad), "A source without flags was accepted");
    bad = good, bad.flags = 0x4000;
    require(validateVolumeSource(bad), "An unknown source flag was accepted");
    bad = good, bad.radius = -1;
    require(validateVolumeSource(bad), "A negative source radius was accepted");
    bad = good, bad.density = 5;
    require(validateVolumeSource(bad), "A density above 4 was accepted");
    PhysicsRegistry registry;
    const remixapi_VolumeSourceEXT pair[2] = {source(0, 7), source(4, 7)};
    require(registry.emit(pair, 2) == REMIXAPI_ERROR_CODE_SUCCESS, "Sources were refused");
    const remixapi_VolumeSourceEXT mixed[2] = {source(0, 0), bad};
    require(registry.emit(mixed, 2) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "An invalid source was taken");
    require(registry.emit(nullptr, 1) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "Null sources were taken");
    auto frame = registry.publish(step(.1, 1));
    require(frame.sources.size() == 2, "A refused call left sources");
    require(frame.groups.size() == 1 && frame.groups[0].id == 7 && approx(frame.groups[0].min[0], -1) &&
                approx(frame.groups[0].max[0], 5),
            "The group's bounds were not its sources'");
    require(!frame.empty() && frame.sourcesVisible, "A frame with sources was empty");
    frame = registry.publish(step(.5, 1));
    require(frame.sources.empty() && frame.groups.size() == 1 && frame.sourcesVisible && !frame.empty(),
            "The group or its smoke went before the linger time");
    frame = registry.publish(step(.6, 1));
    require(frame.groups.empty() && !frame.sourcesVisible && frame.empty(), "The group stayed past the linger time");
    auto budget = step(.1, 1);
    budget.maxSources = 3;
    registry.publish(budget);
    std::vector<remixapi_VolumeSourceEXT> many(10, source(0, 0));
    registry.emit(many.data(), uint32_t(many.size()));
    require(registry.publish(budget).sources.size() == 3, "The source budget was not kept");
    auto off = step(.1, 1);
    off.enabled = false;
    registry.emit(many.data(), 2);
    require(registry.publish(off).sources.empty(), "A disabled frame had sources");
    require(registry.publish(step(.1, 1)).sources.empty(), "Sources outlived their frame");
  }
  {
    // Vapour, pushes and shots: each a list of its own, none of them smoke.
    PhysicsRegistry registry;
    remixapi_VolumeSourceEXT several[3] = {source(1, 7), source(2, 0), source(3, 0)};
    several[0].flags = REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT;
    several[1].flags = REMIXAPI_VOLUME_SOURCE_PUSH_EXT;
    several[2].flags = REMIXAPI_VOLUME_SOURCE_SHOT_EXT;
    require(registry.emit(several, 3) == REMIXAPI_ERROR_CODE_SUCCESS, "The new sources were refused");
    remixapi_VolumeSourceShadeEXT shade{REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_SHADE_EXT, nullptr, 2};
    several[0].pNext = &shade;
    require(registry.emit(several, 1) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "A shade above 1 was taken");
    shade.shade = .25f;
    registry.emit(several, 1);
    auto mixed = several[0];
    mixed.flags |= REMIXAPI_VOLUME_SOURCE_SMOKE_EXT;
    require(registry.emit(&mixed, 1) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "Vapour was taken as smoke too");
    auto frame = registry.publish(step(.02));
    require(frame.vapours.size() == 2 && frame.vapours[0].shade == 1 && frame.vapours[1].shade == .25f &&
                frame.pushes.size() == 2 && frame.sources.empty() && frame.smokeFrame().empty(),
            "The new sources went elsewhere");
    require(frame.vapourFrame().groups.size() == 1 && frame.smokeFrame().groups.empty() &&
                frame.flameFrame().groups.empty(),
            "Vapour's group is not its own");
    frame = registry.publish(step(.5));
    require(frame.pushes.empty() && frame.vapoursVisible && !frame.vapourFrame().empty(),
            "Vapour went with its source");
    require(registry.publish(step(1)).vapourFrame().empty(), "Vapour never went");
  }
  {
    // Flames: apart from the explosions' sources, their groups' bounds the
    // last frame's (a fire moves), a frame of their own.
    auto flame = source(0, 7);
    flame.flags = REMIXAPI_VOLUME_SOURCE_FLAME_EXT;
    require(!validateVolumeSource(flame), "A flame was rejected");
    auto mixed = flame;
    mixed.flags |= REMIXAPI_VOLUME_SOURCE_SMOKE_EXT;
    require(validateVolumeSource(mixed), "A flame that is smoke too was accepted");
    PhysicsRegistry registry;
    registry.emit(&flame, 1);
    auto frame = registry.publish(step(.1, 1));
    require(frame.empty() && frame.sources.empty(), "Flames woke the explosions' simulation");
    require(!frame.flameFrame().empty() && frame.flameFrame().sources.size() == 1 &&
                frame.flameFrame().groups.size() == 1,
            "Flames had no frame of their own");
    flame.position.x = 50;
    const auto smoke = source(0, 7); // another kind of group with the same id
    registry.emit(&flame, 1);
    registry.emit(&smoke, 1);
    frame = registry.publish(step(.1, 1));
    require(frame.groups.size() == 2 && frame.flameFrame().groups.size() == 1, "Flames shared a smoke's group");
    require(approx(frame.flameFrame().groups[0].min[0], 49) && approx(frame.flameFrame().groups[0].max[0], 51),
            "A fire's bounds did not move with it");
    frame = registry.publish(step(.5, 1));
    require(frame.flamesVisible && frame.flameFrame().sources.empty(), "A fire's smoke went at once");
    require(!registry.publish(step(1.1, 1)).flamesVisible, "A fire stayed past the linger time");
  }
  {
    // Splashes: alone, given to one frame, and nothing for the simulation.
    auto splash = source(0, 0);
    splash.flags = REMIXAPI_VOLUME_SOURCE_SPLASH_EXT;
    require(!validateVolumeSource(splash), "A splash was rejected");
    auto mixed = splash;
    mixed.flags |= REMIXAPI_VOLUME_SOURCE_FIRE_EXT;
    require(validateVolumeSource(mixed), "A splash of fire was accepted");
    PhysicsRegistry registry;
    registry.emit(&splash, 1);
    const auto frame = registry.publish(step(.1, 1));
    require(frame.splashes.size() == 1 && frame.empty(), "A splash was lost, or woke the simulation");
    require(registry.publish(step(.1, 1)).splashes.empty(), "A splash struck twice");
  }
  std::puts("physics registry ok");
}
