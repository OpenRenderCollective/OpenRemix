// Replacements of a host's scene instances that stand still are held
// (usd/replaceable.h, Submission::Still): they draw, lights included, without
// being asked for. Every event that must end or change that, and random
// histories compared with asking for each of them every frame.
//   kept <scratch directory>
#include "usd/mods.h"
#include "usd/replaceable.h"
#include "scene/resources.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace remix;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
  std::filesystem::path directory;

  // Mesh kinds are 0x1000 + k. 0: two meshes. (They bind no
  // material: they wear the host's.)
  // 1: a mesh, plants with a draw distance and a light. 2: plants only. 3: like
  // 0. 4: the host's draw goes on beside it. 5: a light alone. 6: not in the mod.
  std::string modText(int version) {
    const auto mesh = [&](const char *name, float size) {
      const auto s = std::to_string(size + .125f * float(version));
      return std::string("def Mesh \"") + name + "\" {\npoint3f[] points = [(0,0,0),(" + s + ",0,0),(0," + s +
             ",0)]\nint[] faceVertexCounts = [3]\nint[] faceVertexIndices = [0,1,2]\n}\n";
    };
    const auto plants = [&](int count, float spacing) {
      std::string text = "def PointInstancer \"plants\" {\nrel prototypes = <plant>\nfloat remix:cullingRadius = 30\n"
                         "float remix:fadeStartRadius = 20\nint[] protoIndices = [";
      for (int i = 0; i < count; ++i)
        text += i ? ",0" : "0";
      text += "]\npoint3f[] positions = [";
      for (int i = 0; i < count; ++i)
        text += (i ? ",(" : "(") + std::to_string(float(i % 12) * spacing) + "," +
                std::to_string(float(i / 12) * spacing) + ",0)";
      return text + "]\n" + mesh("plant", .5f) + "}\n";
    };
    const std::string light =
        "def SphereLight \"lamp\" {\nfloat inputs:radius = 1\nfloat inputs:intensity = " +
        std::to_string(10 + version) +
        "\ndouble3 xformOp:translate = (0, 0, 2)\nuniform token[] xformOpOrder = [\"xformOp:translate\"]\n}\n";
    std::string text =
        "#usda 1.0\n(\nmetersPerUnit = 1\nupAxis = \"Z\"\n)\ndef Xform \"RootNode\" { def Scope \"meshes\" {\n";
    const auto replace = [&](int kind, const std::string &what, bool preserve = false) {
      char name[32];
      std::snprintf(name, sizeof name, "mesh_%016X", 0x1000 + kind);
      text += std::string("def Xform \"") + name +
              "\" {\ncustom int preserveOriginalDrawCall = " + (preserve ? "1" : "0") + "\n" + what + "}\n";
    };
    replace(0, mesh("a", 1) + mesh("b", 2));
    replace(1, mesh("a", 3) + plants(200, 2) + light);
    replace(2, plants(version % 2 ? 150 : 100, 1.5f));
    if (version % 3 != 1)
      replace(3, mesh("a", 4));
    replace(4, mesh("a", 5), true);
    replace(5, light);
    return text + "}\n}\n";
  }
  void writeMod(int version) {
    std::filesystem::create_directories(directory / "a");
    std::ofstream(directory / "a/mod.usda") << modText(version);
  }

  constexpr int kinds = 7;
  // A host with scene instances: through the calls the API makes.
  struct Host {
    NativeResources r, shown;
    usd::SceneReplacements replacements;
    std::vector<uint64_t> handles;
    float eye[3] = {};
    bool publish = false, whole = false; // whole: asks for every replacement each frame
    bool repeats = false;                // replays twice: what has no identity of the host's draws twice
    size_t held = 0;

    Host() {
      r.setPersistentStatic(true);
      r.setKeepStillMods(true);
      r.setRetainedValidation(true);
      for (int k = 0; k < kinds; ++k) {
        material(k, .1f * float(k));
        mesh(k, k);
      }
    }
    void material(int k, float shade) {
      remixapi_MaterialInfoOpaqueEXT opaque{};
      opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      opaque.albedoConstant = {shade, .5f, .5f};
      opaque.opacityConstant = 1;
      opaque.alphaTestType = 7;
      remixapi_MaterialInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      info.hash = 0x500 + uint64_t(k);
      info.pNext = &opaque;
      remixapi_MaterialHandle handle;
      r.createMaterial(info, handle);
    }
    static remixapi_MeshHandle meshHandle(int k) { return reinterpret_cast<remixapi_MeshHandle>(uintptr_t(0x900 + k)); }
    void mesh(int k, int materialOf, float size = 1) {
      remixapi_HardcodedVertex v[3]{};
      v[1].position[0] = size;
      v[2].position[1] = size;
      v[0].position[2] = float(k);
      const uint32_t indices[] = {0, 1, 2};
      remixapi_MeshInfoSurfaceTriangles s{};
      s.vertices_values = v;
      s.vertices_count = 3;
      s.indices_values = indices;
      s.indices_count = 3;
      s.material = reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(0x500 + materialOf));
      remixapi_MeshInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
      info.hash = 0x900 + uint64_t(k);
      info.surfaces_values = &s;
      info.surfaces_count = 1;
      remixapi_MeshHandle handle;
      r.createMesh(info, handle);
    }
    template <class F> void described(int kind, uint64_t id, float x, float y, F &&use) {
      remixapi_InstanceInfoReplacementHashEXT key{};
      key.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_REPLACEMENT_HASH_EXT;
      key.meshHash = 0x1000 + uint64_t(kind);
      remixapi_InstanceIdentityEXT identity{};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = id;
      identity.rasterVisible = 1;
      identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
      if (id)
        key.pNext = &identity;
      remixapi_InstanceInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
      info.pNext = &key;
      info.mesh = meshHandle(kind);
      info.transform = at(x, y);
      use(info);
    }
    static remixapi_Transform at(float x, float y) {
      remixapi_Transform t{};
      for (int c = 0; c < 3; ++c)
        t.matrix[c][c] = 1;
      t.matrix[0][3] = x;
      t.matrix[1][3] = y;
      return t;
    }
    uint64_t add(int kind, uint64_t id, float x, float y) {
      uint64_t handle = 0;
      described(kind, id, x, y, [&](const auto &info) {
        handle = r.createRetained(info);
        replacements.describe(r, handle, info);
      });
      handles.push_back(handle);
      return handle;
    }
    void describe(uint64_t handle, int kind, uint64_t id, float x, float y) {
      described(kind, id, x, y, [&](const auto &info) {
        r.updateRetained(handle, info);
        replacements.describe(r, handle, info);
      });
    }
    void change(uint64_t handle, uint32_t fields, float x, float y, bool visible) {
      const remixapi_SceneInstanceChangeEXT u{handle, fields, visible, at(x, y)};
      replacements.change(r, &u, 1);
    }
    void move(uint64_t handle, float x, float y) { change(handle, REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT, x, y, true); }
    void show(uint64_t handle, bool visible) { change(handle, REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT, 0, 0, visible); }
    void remove(uint64_t handle) {
      r.destroyRetained(&handle, 1);
      replacements.remove(handle);
      std::erase(handles, handle);
    }
    // DrawInstance, as src/native/api/resources.cpp.
    void draw(int kind, uint64_t id, float x, float y) {
      described(kind, id, x, y, [&](const auto &info) {
        try {
          if (!usd::modInstance(r, info, 0x1000 + uint64_t(kind)))
            r.drawInstance(info);
        } catch (remixapi_ErrorCode) {
        }
      });
    }
    void camera() {
      remixapi_CameraInfo info{};
      info.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
      for (int i = 0; i < 4; ++i)
        info.view[i][i] = info.projection[i][i] = 1;
      for (int c = 0; c < 3; ++c)
        info.view[3][c] = -eye[c];
      r.setupCamera(info);
    }
    void drawScene(const float *origin = nullptr) {
      if (whole)
        usd::wakeHeld();
      replacements.offer(r, origin);
      r.drawRetained(origin);
    }
    // Present: what the frame shows, and on to the next.
    std::vector<std::string> present() {
      usd::drawKeptMods(r);
      require(!r.retainedStatistics().mismatches, "the renderer's own checks");
      held = usd::heldInstances();
      auto *seen = &r;
      if (publish) {
        r.publishFrame(shown);
        seen = &shown;
        std::vector<uint64_t> changes;
        shown.takeStaticChanges(changes);
      }
      seen->expandStatic();
      std::vector<std::string> list;
      std::map<uint64_t, int> identities;
      for (const auto &d : seen->draws()) {
        char line[200];
        std::snprintf(line, sizeof line, "mesh %.3f,%.1f in %.3f,%.3f at %.3f,%.3f,%.3f",
                      d.surface->vertices[1].position[0], d.surface->vertices[0].position[2], d.material->tint[0],
                      d.material->tint[1], d.model[12], d.model[13], d.model[14]);
        list.push_back(line);
        require(!d.instanceId || ++identities[d.instanceId] == 1 || repeats, "an identity draws once");
      }
      for (const auto &light : seen->sphereLights()) {
        char line[200];
        std::snprintf(line, sizeof line, "light at %.3f,%.3f,%.3f of %.3f", light.position[0], light.position[1],
                      light.position[2], light.radiance[0]);
        list.push_back(line);
      }
      seen->finishFrame();
      usd::modBoundary(r);
      std::sort(list.begin(), list.end());
      return list;
    }
    std::vector<std::string> frame() {
      camera();
      drawScene();
      return present();
    }
    std::vector<std::string> frames(int count) {
      std::vector<std::string> last;
      for (int i = 0; i < count; ++i)
        last = frame();
      return last;
    }
    void load() {
      for (int i = 0; i < 20000 && usd::modStatus().loading; ++i) {
        frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      require(!usd::modStatus().loading, "the mods load");
    }
    void begin(int version) {
      writeMod(version);
      require(usd::configureMods(directory.string().c_str(), 1, 2, false) == REMIXAPI_ERROR_CODE_SUCCESS, "mods begin");
      load();
    }
    void swap(int version) {
      writeMod(version);
      usd::reloadMods();
      frame();
      load();
    }
  };
  size_t count(const std::vector<std::string> &list, const char *start) {
    return size_t(std::count_if(list.begin(), list.end(), [&](const auto &line) { return line.starts_with(start); }));
  }

  constexpr int settle = 20;
  void events() {
    Host h;
    const auto house = h.add(0, 71, 100, 0), lamp = h.add(1, 72, 0, 0), wall = h.add(3, 0, 200, 0);
    h.add(6, 74, 300, 0);
    h.add(5, 75, 400, 0);
    h.begin(0);
    auto drawn = h.frames(settle);
    // The house, the lamp's mesh and its plants near the camera, the wall, the
    // one no mod names; two lights.
    const size_t plants = count(drawn, "mesh 0.500");
    require(count(drawn, "mesh") == 2 + 1 + plants + 1 + 1 && plants > 20 && plants < 200 && count(drawn, "light") == 2,
            "all of it draws");
    require(h.held == 3 && h.replacements.offered() == 1, "still replacements are held, a light alone is asked for");
    h.frame();
    require(h.r.retainedStatistics().visited == 0, "nothing is looked at while nothing changes");
    const auto same = [&](const char *what) { require(h.frame() == drawn, what); };

    // Moved: at once, and held again later. Its light moves along.
    h.move(lamp, 0, 1);
    auto moved = h.frame();
    require(h.held == 2 && count(moved, "light at 0.000,1.000,2.000") == 1 && count(moved, "light") == 2 &&
                count(moved, "mesh 3.000,0.0 in 0.100,0.500 at 0.000,1.000") == 1,
            "a moved host instance takes its replacement and light along in the same frame");
    h.move(lamp, 0, 0);
    same("and back");
    h.frames(settle);
    same("held again it is the same");
    require(h.held == 3, "held again");

    // Hidden: gone in the same frame, light too, without writing the set out.
    h.show(lamp, false);
    auto hidden = h.frame();
    require(count(hidden, "mesh") == count(drawn, "mesh") - 1 - plants && count(hidden, "light") == 1 && h.held == 2,
            "hidden: nothing of it is left in the frame");
    h.frames(3);
    h.show(lamp, true);
    same("shown: all of it at once");
    require(h.held == 3, "shown, it needs no time to be held");

    // Described again: the same, then as something else.
    h.describe(lamp, 1, 72, 0, 0);
    same("described as it was");
    h.describe(lamp, 6, 72, 0, 0);
    auto other = h.frame();
    require(count(other, "light") == 1 && count(other, "mesh 1.000,6.0") == 2 && count(other, "mesh 0.500") == 0,
            "described as something no mod names");
    h.describe(lamp, 1, 72, 0, 0);
    same("and as before");
    h.frames(settle);

    // The host's mesh gets another material: a replacement that binds none
    // wears it at once.
    require(count(drawn, "mesh 2.000,0.0 in 0.000,0.500") == 1, "the host's material");
    h.mesh(0, 5, 2);
    require(count(h.frame(), "mesh 2.000,0.0 in 0.500,0.500") == 1, "its mesh made anew, in another material");
    h.frames(settle);
    h.material(5, .9f);
    require(count(h.frame(), "mesh 2.000,0.0 in 0.900,0.500") == 1 && h.held == 3, "that material changed");
    h.material(5, .5f);
    h.mesh(0, 0);
    h.frames(settle);
    same("the host's mesh as before");
    h.r.destroyMesh(Host::meshHandle(6));
    require(h.frame().size() == drawn.size() - 1, "a destroyed mesh no mod replaces is gone");
    h.mesh(6, 6);
    same("and back");

    // Two at one place are one; the second takes over when the first goes.
    const auto twin = h.add(3, 0, 200, 0);
    for (int i = 0; i < settle; ++i)
      same("a second one at the same place draws nothing more");
    require(h.held == 4, "it is held as well");
    h.remove(wall);
    same("the first removed, the second draws");
    h.frames(settle);
    require(h.held == 3, "and is held");
    h.remove(twin);
    require(h.frame().size() == drawn.size() - 1, "removed: gone in the same frame");
    h.add(3, 0, 200, 0);
    same("added");
    h.frames(settle);

    // The host draws the same itself, ahead of the scene and after it.
    h.camera();
    h.draw(0, 71, 100, 0);
    h.drawScene();
    require(h.present() == drawn, "the host's own draw comes first, the kept one stays out");
    h.camera();
    h.drawScene();
    h.draw(0, 71, 100, 0);
    require(h.present() == drawn, "the host's own draw repeats a held one");
    h.frames(settle);
    same("held again");

    // A second replay in the frame repeats what has no caller's identity, as
    // ever, and nothing of a mod's.
    h.camera();
    h.drawScene();
    h.drawScene();
    require(count(h.present(), "mesh 0.500") == plants, "a second replay does not repeat a replacement");
    same("nor change the next frame");
    // A frame without the scene.
    h.camera();
    const auto without = h.present();
    require(count(without, "light") == 0 && count(without, "mesh 0.500") == 0, "a frame the scene is not drawn in");
    same("drawn again, it is all there");
    h.frames(settle);
    require(h.held == 3, "and held");

    // Relative to an origin.
    const float origin[3] = {10, 0, 0};
    for (int i = 0; i < 2 * settle; ++i) {
      h.eye[0] = -10;
      h.camera();
      h.drawScene(origin);
      const auto rebased = h.present();
      require(rebased.size() == drawn.size() && count(rebased, "mesh 1.000,0.0 in 0.000,0.500 at 90.000,") == 1 &&
                  count(rebased, "light at -10.000,0.000,2.000") == 1,
              "a rebased scene moves replacements once, however long it stands still");
    }
    h.eye[0] = 0;
    same("and back at the world's origin");
    h.frames(settle);

    // Switches.
    usd::setModLightScale("a", 3);
    h.frame();
    require(count(h.frame(), "light at 0.000,0.000,2.000 of 30") == 1, "a mod's light scale reaches held lights");
    usd::setModLightScale("a", 1);
    h.frame();
    same("and back");
    usd::setModParts("a", {.lights = false});
    h.frame();
    require(count(h.frame(), "light") == 0, "a mod's lights off");
    usd::setModParts("a", {.meshes = false});
    h.frame();
    require(count(h.frame(), "mesh 0.500") == 0, "a mod's meshes off");
    usd::setModParts("a", {.keepOriginal = true});
    h.frame();
    require(h.frames(settle).size() == drawn.size() + 4 && h.held == 3, "the host's meshes beside the mod's");
    usd::setModParts("a", {});
    usd::setModsEnabled(false);
    h.frame();
    require(count(h.frame(), "mesh") == 5 && h.held == 0, "mods off: the host's own");
    usd::setModsEnabled(true);
    h.frame();
    same("mods on");
    h.frames(settle);
    h.r.setKeepStillMods(false);
    same("nothing is kept: the same picture");
    require(h.held == 0, "nor held");
    h.r.setKeepStillMods(true);
    h.r.setPersistentStatic(false);
    h.frames(settle);
    same("without the static set");
    h.r.setPersistentStatic(true);
    h.frames(settle);
    same("with it");

    // Another track's mod, then the first again: nothing left, nothing twice.
    const size_t registered = h.r.retainedCount();
    for (int version : {1, 2, 0}) {
      h.swap(version);
      h.frames(settle);
    }
    same("the mods changed and changed back");
    h.frames(settle);
    require(h.r.retainedCount() == registered && h.held == 3, "no scene instance is left of a mod that went");
    // Destroyed, all of it goes.
    for (const auto handle : std::vector<uint64_t>(h.handles))
      h.remove(handle);
    require(h.frame().empty() && h.held == 0, "an empty scene");
    h.frames(620);
    require(h.r.retainedCount() == 0, "and nothing kept of it after a while");
    (void)house;
    usd::stopMods(h.r);
  }

  // What stands still is what it was before it was kept: same identities, so
  // that history and lights go on through hold and release.
  void identities() {
    Host h;
    h.add(1, 0, 0, 0);
    h.begin(0);
    const auto ids = [&] {
      h.camera();
      h.drawScene();
      usd::drawKeptMods(h.r);
      h.r.expandStatic();
      std::vector<uint64_t> list;
      // (Without the plants: some are at the edge of their distance.)
      for (const auto &d : h.r.draws())
        if (d.surface->vertices[1].position[0] == 3)
          list.push_back(d.instanceId);
      for (const auto &light : h.r.sphereLights())
        list.push_back(light.id);
      std::sort(list.begin(), list.end());
      h.r.finishFrame();
      usd::modBoundary(h.r);
      return list;
    };
    const auto first = ids();
    require(first.size() == 2, "a mesh and a light");
    for (int i = 0; i < settle; ++i)
      require(ids() == first, "the same identities, kept or not");
    require(usd::heldInstances() == 1, "held");
    h.move(h.handles[0], .1f, 0);
    require(ids() == first, "a held instance that moves on keeps its identity");
    // Another where it stood until now has an identity of its own.
    for (int i = 0; i < settle; ++i)
      ids();
    h.add(1, 0, 0, 0);
    auto both = ids();
    require(both.size() == 4 && std::adjacent_find(both.begin(), both.end()) == both.end(), "two beside each other");
    for (int i = 0; i < settle; ++i)
      require(ids() == both, "and go on as they are");
    // Taken away, their lights are destroyed.
    const auto lights = [&] {
      return std::count_if(both.begin(), both.end(), [&](uint64_t id) { return h.r.lightSource(id) != nullptr; });
    };
    require(lights() == 2, "a light each");
    for (const auto handle : std::vector<uint64_t>(h.handles))
      h.remove(handle);
    ids();
    ids();
    require(lights() == 0, "no light is left of what went");
    usd::stopMods(h.r);
  }

  // Draw distances: the camera on a random way, against every place looked at.
  void distances() {
    Host h;
    for (int i = 0; i < 12; ++i)
      h.add(i % 2 ? 1 : 2, 100 + uint64_t(i), float(i % 4) * 25, float(i / 4) * 30);
    h.begin(0);
    h.frames(settle);
    std::mt19937 random(5);
    const auto step = [&](float size) { return (float(random() % 2001) / 1000 - 1) * size; };
    for (int i = 0; i < 1500; ++i) {
      const float size = i % 100 == 99 ? 60.f : i % 7 ? .3f : 3.f;
      for (int c = 0; c < 2; ++c)
        h.eye[c] = std::clamp(h.eye[c] + step(size), -40.f, 130.f);
      h.camera();
      h.drawScene();
      // Nearer than its distance: drawn. Further than a tenth beyond: not.
      std::map<std::pair<float, float>, bool> there;
      for (const auto &e : h.r.retainedInstances())
        if (e.visible && !e.records.empty())
          there[{e.description.model[12], e.description.model[13]}] = true;
      for (int k = 0; k < 12; ++k)
        for (int n = 0, count = k % 2 ? 200 : 100; n < count; ++n) {
          const float spacing = k % 2 ? 2 : 1.5f, x = float(k % 4) * 25 + float(n % 12) * spacing,
                      y = float(k / 4) * 30 + float(n / 12) * spacing;
          const float distance = std::hypot(x - h.eye[0], y - h.eye[1]);
          const bool drawn = there.contains({x, y});
          require(distance > 19.999f || drawn, "a place nearer than its distance draws");
          // (Another of the instances may have a plant or its mesh there.)
          require(distance < 33.01f || !drawn || !n || x == std::floor(x / 25) * 25, "a place far beyond it does not");
        }
      h.present();
    }
    require(h.held == 12, "held all the way");
    usd::stopMods(h.r);
  }

  // The same history three times: as the runtime draws it, asking for every
  // replacement each frame, and with nothing kept: each drawn anew.
  enum class Way { runtime, askAll, sendAnew };
  struct Frame {
    std::vector<std::string> lines;
    std::array<float, 3> eye;
    bool skipped = false; // the host did not draw its scene instances
  };
  std::vector<Frame> history(uint32_t seed, Way way) {
    Host h;
    h.whole = way == Way::askAll;
    h.r.setKeepStillMods(way != Way::sendAnew);
    h.publish = seed % 2;
    std::mt19937 random(seed);
    const auto pick = [&](uint32_t n) { return uint32_t(random() % n); };
    std::vector<Frame> frames;
    struct Place {
      uint64_t handle;
      int kind;
      uint64_t id;
      float x, y;
      bool visible;
    };
    std::vector<Place> places;
    uint64_t next = 1000;
    // (A host names all the instances of a mesh, or none.)
    const auto named = [&](int kind) { return (uint32_t(kind) + seed) % 3 ? ++next : 0; };
    const auto add = [&] {
      Place p{0, int(pick(kinds)), 0, float(pick(12)) * 8, float(pick(12)) * 8, true};
      if (!places.empty() && !pick(6)) // Two at one place.
        p.kind = places.back().kind, p.x = places.back().x, p.y = places.back().y;
      p.id = named(p.kind);
      p.handle = h.add(p.kind, p.id, p.x, p.y);
      places.push_back(p);
    };
    for (int i = 0; i < 25; ++i)
      add();
    h.begin(0);
    h.frames(2 * settle);
    int version = 0;
    for (int frame = 0; frame < 420; ++frame) {
      const bool busy = frame % 40 < 14;
      uint32_t drawnBefore = 0, drawnAfter = 0, twice = 0;
      const float *origin = nullptr;
      const float rebased[3] = {4, 5, 0};
      bool skipped = false;
      if (busy) {
        for (uint32_t events = pick(4); events; --events) {
          const uint32_t what = pick(24), index = pick(uint32_t(places.size()));
          auto &p = places[index];
          if (what < 4)
            add();
          else if (what < 8) {
            p.x += float(pick(3)) * .5f - .5f;
            h.move(p.handle, p.x, p.y);
          } else if (what < 12) {
            p.visible = pick(2);
            h.show(p.handle, p.visible);
          } else if (what < 14) {
            p.kind = int(pick(kinds));
            p.id = named(p.kind);
            h.describe(p.handle, p.kind, p.id, p.x, p.y);
          } else if (what < 17) {
            h.remove(p.handle);
            places.erase(places.begin() + index);
            if (places.size() < 5)
              add();
          } else if (what == 17)
            h.mesh(int(pick(kinds)), int(pick(kinds)), 1 + float(pick(3)));
          else if (what == 18)
            h.material(int(pick(kinds)), float(pick(100)) * .01f);
          else if (what == 19)
            drawnBefore = 1 + index;
          else if (what == 20)
            drawnAfter = 1 + index;
          else if (what == 21)
            twice = 1;
          else if (what == 22)
            origin = rebased;
          else
            skipped = true;
        }
        if (!pick(3)) {
          const float step = pick(5) ? .5f : 20.f;
          h.eye[0] = std::clamp(h.eye[0] + (float(pick(3)) - 1) * step, 0.f, 90.f);
          h.eye[1] = std::clamp(h.eye[1] + (float(pick(3)) - 1) * step, 0.f, 90.f);
        }
      }
      // A mod switched, or another track's: over a stretch of still frames.
      if (frame % 40 == 14 && !pick(2)) {
        switch (pick(5)) {
        case 0:
        case 1:
          h.swap(version = (version + 1) % 4);
          break;
        case 2:
          usd::setModParts("a", {.lights = pick(2) != 0, .keepOriginal = pick(2) != 0});
          break;
        case 3:
          usd::setModLightScale("a", 1 + float(pick(3)));
          break;
        default:
          h.r.setKeepStillMods(pick(3) != 0 && way != Way::sendAnew);
        }
        h.frames(2 * settle);
      }
      h.camera();
      const auto draw = [&](uint32_t which) {
        if (which && which <= places.size()) {
          const auto &p = places[which - 1];
          h.draw(p.kind, p.id, p.x - (origin ? origin[0] : 0), p.y - (origin ? origin[1] : 0));
        }
      };
      draw(drawnBefore);
      if (!skipped)
        h.drawScene(origin);
      if (twice && !skipped)
        h.drawScene(origin);
      draw(drawnAfter);
      h.repeats = twice;
      frames.push_back({h.present(), std::to_array(h.eye), skipped});
      h.repeats = false;
    }
    for (const auto &p : std::vector<Place>(places))
      h.remove(p.handle);
    frames.push_back({h.frame(), std::to_array(h.eye)});
    require(frames.back().lines.empty(), "nothing is left of an emptied scene");
    usd::stopMods(h.r);
    return frames;
  }
  // A plant that is kept goes a tenth beyond its distance, one drawn anew at it.
  bool atItsDistance(const std::string &line, const float *eye) {
    float size, z, tint[2], x, y;
    return std::sscanf(line.c_str(), "mesh %f,%f in %f,%f at %f,%f", &size, &z, &tint[0], &tint[1], &x, &y) == 6 &&
           size < 1 && std::hypot(x - eye[0], y - eye[1]) > 19.99f && std::hypot(x - eye[0], y - eye[1]) < 33.01f;
  }
  void randomised() {
    for (uint32_t seed = 1; seed <= 12; ++seed) {
      const auto now = history(seed, Way::runtime);
      for (const auto way : {Way::askAll, Way::sendAnew}) {
        const auto other = history(seed, way);
        for (size_t f = 0; f < now.size(); ++f) {
          // (With replacements kept, a replay is made for them at Present, of
          // the host's as well.)
          if (way == Way::sendAnew && now[f].skipped)
            continue;
          std::vector<std::string> only;
          std::set_symmetric_difference(now[f].lines.begin(), now[f].lines.end(), other[f].lines.begin(),
                                        other[f].lines.end(), std::back_inserter(only));
          if (way == Way::sendAnew)
            std::erase_if(only, [&](const auto &line) { return atItsDistance(line, now[f].eye.data()); });
          if (only.empty())
            continue;
          for (size_t i = 0; i < only.size() && i < 12; ++i)
            std::fprintf(stderr, "%s %s\n",
                         std::binary_search(now[f].lines.begin(), now[f].lines.end(), only[i]) ? "+" : "-",
                         only[i].c_str());
          std::fprintf(stderr, "seed %u, frame %zu: %zu, not %zu\n", seed, f, now[f].lines.size(),
                       other[f].lines.size());
          require(false, way == Way::askAll ? "held replacements draw as when asked for every frame"
                                            : "kept replacements draw as those drawn anew");
        }
      }
    }
  }
} // namespace

int main(int argc, char **argv) {
  require(argc >= 2, "a scratch directory");
  directory = argv[1];
  directory /= "mods";
#ifdef _WIN32
  _putenv_s("OPENREMIX_USD_CACHE", "0");
#else
  setenv("OPENREMIX_USD_CACHE", "0", 1);
#endif
  events();
  identities();
  distances();
  randomised();
  std::filesystem::remove_all(directory);
  std::puts("Held replacements draw as when asked for every frame");
}
