#include "scene/fixtures.h"
#include <cstring>
#include <random>
#include <string>
#include <vector>

// Scene instances that nothing touched are not looked at by a replay
// (scene/retained.cpp). Every frame of a random history must still draw what a
// walk of the whole table draws: the same history goes to a table that walks
// all of it each frame, and the draw lists are compared.
using namespace remix;
using namespace remix::test;
namespace {
  remixapi_SceneInstanceChangeEXT change(uint64_t handle, uint32_t fields, float x, bool visible) {
    remixapi_SceneInstanceChangeEXT u{};
    u.instance = handle;
    u.fields = fields;
    for (int c = 0; c < 3; ++c)
      u.transform.matrix[c][c] = 1;
    u.transform.matrix[0][3] = x;
    u.visible = visible;
    return u;
  }
  remixapi_MaterialHandle glowing(NativeResources &r, uint64_t hash, float value, float glow) {
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {value, value, value};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.hash = hash;
    info.pNext = &opaque;
    info.emissiveIntensity = glow;
    info.emissiveColorConstant = {glow, glow, glow};
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    return handle;
  }
  // What of a draw can differ, by value: the tables share no objects.
  std::string text(const scene::Draw &d) {
    char line[256];
    std::snprintf(
        line, sizeof line,
        "%llx mesh %.0f,%.0f material %.4f %.4f at %.4f,%.4f,%.4f class %u cut %u cull %u visible %u compare %u",
        (unsigned long long)d.instanceId, 255 * d.surface->vertices[0].color[0], 255 * d.surface->vertices[0].color[1],
        d.material->tint[0], d.material->emission[0], d.model[12], d.model[13], d.model[14], d.classification,
        d.cutGroup, d.cameraCull, d.rasterVisible, d.compare);
    return line;
  }

  struct Table {
    NativeResources r;
    std::vector<uint64_t> handles;
    std::vector<std::string> frame; // the last frame's list
    size_t before = 0, emissive = 0;
    void describe(uint32_t kind, uint64_t id, uint64_t mesh, uint64_t material, float x, uint64_t replaces) {
      auto info = instance(reinterpret_cast<remixapi_MeshHandle>(uintptr_t(mesh)));
      info.transform.matrix[0][3] = x;
      remixapi_InstanceIdentityEXT identity{};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = id;
      identity.rasterVisible = 1;
      identity.classification = kind % 7 == 1 ? REMIXAPI_INSTANCE_DYNAMIC_EXT : REMIXAPI_INSTANCE_STATIC_EXT;
      if (id)
        info.pNext = &identity;
      remixapi_InstanceInfoMaterialEXT own{};
      own.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_EXT;
      own.material = reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(material));
      own.pNext = info.pNext;
      if (material)
        info.pNext = &own;
      remixapi_InstanceInfoMaskEXT mask{};
      mask.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MASK_EXT;
      mask.group = 1 + kind % 5;
      mask.role = kind % 11 == 3 ? REMIXAPI_INSTANCE_MASK_SOURCE_EXT : REMIXAPI_INSTANCE_MASK_CUT_EXT;
      mask.pNext = info.pNext;
      if (kind % 11 == 3 || kind % 11 == 4)
        info.pNext = &mask;
      remixapi_InstanceInfoCameraCullingEXT culling{};
      culling.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_CULLING_EXT;
      culling.flags = REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT;
      culling.pNext = info.pNext;
      if (kind % 13 == 5)
        info.pNext = &culling;
      if (replaces)
        r.updateRetained(replaces, info);
      else
        handles.push_back(r.createRetained(info));
    }
  };

  void randomised(uint32_t seed, bool publish) {
    std::mt19937 random(seed);
    const auto pick = [&](uint32_t n) { return uint32_t(random() % n); };
    Table tables[2]; // [0] as a renderer uses it, [1] walks everything
    NativeResources shown;
    constexpr uint32_t meshes = 12, materials = 9;
    float shade = .001f;
    for (auto &t : tables) {
      t.r.setPersistentStatic(true);
      t.r.setRetainedValidation(true);
      for (uint32_t m = 0; m < materials; ++m)
        glowing(t.r, 1 + m, .01f * float(m), m % 3 ? 0.f : 1.f);
      for (uint32_t m = 0; m < meshes; ++m)
        quad(t.r, 100 + m, reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(1 + m % materials)), 0xff000000 + m);
    }
    uint32_t color = 1000, still = 0;
    std::vector<uint64_t> changes;
    for (uint32_t frame = 0; frame < 500; ++frame) {
      const uint32_t phase = frame / 100;
      const bool quiet = frame % 10 == 9; // nothing happens: all may rest
      // One history for both tables.
      for (uint32_t events = quiet ? 0 : 1 + pick(5); events; --events) {
        const uint32_t what = pick(26), kind = random(), a = random(), b = random();
        const float x = float(pick(1000)) * .01f;
        shade += .0001f;
        ++color;
        for (auto &t : tables) {
          auto &r = t.r;
          const auto count = uint32_t(t.handles.size());
          const uint64_t mesh = 100 + a % meshes, material = 1 + b % materials;
          const uint64_t id = kind % 3 ? 0 : 5000 + a % 40; // few: they repeat
          const uint64_t some = count ? t.handles[a % count] : 0;
          if (what < 6 || count < 20)
            t.describe(kind, id, mesh, b % 4 ? 0 : material, x, 0);
          else if (what < 8) {
            const auto u = change(some, REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT, x, true);
            r.updateRetained(&u, 1);
          } else if (what < 11) {
            const auto u = change(some, REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT, 0, b % 2);
            r.updateRetained(&u, 1);
          } else if (what < 13)
            t.describe(kind, id, mesh, b % 4 ? 0 : material, x, some);
          else if (what < 15) {
            uint64_t gone[3] = {some, t.handles[b % count], 987654321};
            r.destroyRetained(gone, 3);
            std::erase(t.handles, gone[0]);
            std::erase(t.handles, gone[1]);
          } else if (what == 15) {
            r.dismissRetained(&some, 1);
          } else if (what == 16)
            r.destroyMesh(reinterpret_cast<remixapi_MeshHandle>(uintptr_t(mesh)));
          else if (what < 19)
            quad(r, mesh, reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(r.findMaterial(material) ? material : 0)),
                 0xff000000 + color);
          else if (what == 19)
            r.destroyMaterial(reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(material)));
          else if (what < 22)
            glowing(r, material, shade, b % 2 ? 0.f : 1.f);
          else if (what == 22) {
            // A mod's material: its textures stream in, it goes.
            const auto mod = glowing(r, 50 + b % 4, shade, 0);
            if (a % 3 == 0)
              r.addModMaterial(material, mod);
            else
              for (uint64_t key = 1; key <= materials; ++key)
                if (key % 4 == b % 4)
                  r.updateModMaterial(key, mod);
          } else if (what == 23)
            r.setMaterialSourceHash(reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(material)), 1 + a % 20);
          else if (what == 24) {
            a % 3 ? r.setMaterialSourceHash(reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(material)), 77)
                  : r.setTextureHidden(77, b % 2);
          } else if (what == 25 && phase == 3)
            r.setPersistentStatic(b % 3);
        }
      }
      const uint32_t first = pick(3), last = pick(4), twice = pick(25), rebased = pick(25), id = pick(40),
                     late = pick(6);
      const uint64_t lateHandle = random();
      const float origin[3] = {1, 2, 3};
      for (size_t which = 0; which < 2; ++which) {
        auto &t = tables[which];
        auto &r = t.r;
        const auto drawn = [&](uint64_t identityOf) {
          auto info = instance(reinterpret_cast<remixapi_MeshHandle>(uintptr_t(100)));
          remixapi_InstanceIdentityEXT identity{};
          identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
          identity.instanceId = identityOf;
          identity.rasterVisible = 1;
          identity.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
          info.pNext = &identity;
          try {
            r.drawInstance(info);
          } catch (remixapi_ErrorCode) {
          }
        };
        if (!quiet) {
          // The host draws an identity ahead of the replay: it wins.
          if (!first)
            drawn(5000 + id);
          if (which)
            r.wakeRetained();
          r.drawRetained(!rebased ? origin : nullptr);
          if (!twice)
            r.drawRetained(nullptr);
          // Changed after the replay: from the next frame on.
          if (!late && !t.handles.empty()) {
            const uint64_t handle = t.handles[lateHandle % t.handles.size()];
            const auto u = change(handle, late + 1 + uint32_t(lateHandle >> 9) % 3, 3, lateHandle >> 20 & 1);
            r.updateRetained(&u, 1);
          }
          // And one that a scene instance may have drawn: refused then.
          if (!last)
            drawn(5000 + (id + 7) % 40);
        } else {
          if (which)
            r.wakeRetained();
          r.drawRetained(nullptr);
          if (!which)
            still += r.retainedStatistics().wholeWalks == t.before ? 1 : 0;
        }
        t.before = r.retainedStatistics().wholeWalks;
        t.frame.clear();
        t.emissive = r.staticEmissiveCount();
        t.frame.push_back("groups " + std::to_string(r.cutGroups()) + " culling " + std::to_string(r.cameraCull()) +
                          " masks " + std::to_string(r.masks().size()) + " pending " +
                          std::to_string(r.pendingDrawCount()));
        auto *seen = &r;
        if (publish) {
          if (!which) {
            r.publishFrame(shown);
            seen = &shown;
          }
          if (!which && frame % 3)
            shown.takeStaticChanges(changes);
        } else if (frame % 3)
          r.takeStaticChanges(changes);
        seen->expandStatic();
        for (const auto &d : seen->draws())
          t.frame.push_back(text(d));
        seen->finishFrame();
        const auto &stats = r.retainedStatistics();
        t.frame.push_back("drawn " + std::to_string(stats.appended) + " of " + std::to_string(stats.registered) + ", " +
                          std::to_string(stats.draws) + " draws, " + std::to_string(stats.staticMembers) +
                          " members, " + std::to_string(stats.staticDraws) + " theirs, moving " +
                          std::to_string(stats.moving));
        if (which && publish)
          r.finishFrame();
        require(!stats.mismatches, "The renderer's own check of a replay found it wrong");
        require(!r.persistentStatic() || stats.validations, "A replay is checked");
      }
      if (tables[0].frame != tables[1].frame || tables[0].emissive != tables[1].emissive) {
        for (size_t i = 0; i < std::max(tables[0].frame.size(), tables[1].frame.size()); ++i) {
          const auto at = [&](int t) { return i < tables[t].frame.size() ? tables[t].frame[i].c_str() : "(none)"; };
          if (std::strcmp(at(0), at(1)))
            std::fprintf(stderr, "%zu: %s\n   not %s\n", i, at(0), at(1));
        }
        std::fprintf(stderr, "seed %u, frame %u\n", seed, frame);
        require(false, "A replay draws what a walk of all instances draws");
      }
    }
    require(still > 20, "Most frames without a change need no whole walk");
  }

  // How much a replay looks at, event by event.
  void visits() {
    NativeResources r;
    r.setPersistentStatic(true);
    r.setRetainedValidation(true);
    const auto red = material(r, 1, 1, 0, 0), blue = material(r, 2, 0, 0, 1);
    const auto mesh = quad(r, 10, red), other = quad(r, 11, blue);
    std::vector<uint64_t> handles;
    for (int i = 0; i < 1000; ++i)
      handles.push_back(r.createRetained(instance(i % 100 ? mesh : other, float(i))));
    const auto visited = [&] {
      r.finishFrame();
      r.drawRetained(nullptr);
      require(!r.retainedStatistics().mismatches, "Checked against a whole walk");
      return r.retainedStatistics().visited;
    };
    require(visited() == 1000 && visited() == 0 && r.pendingDrawCount() == 1000, "Nothing changed: none is looked at");
    auto u = change(handles[5], REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT, 0, false);
    r.updateRetained(&u, 1);
    require(visited() == 1 && r.pendingDrawCount() == 999 && visited() == 0, "Hidden: looked at once");
    u.visible = true;
    r.updateRetained(&u, 1);
    r.updateRetained(&u, 1);
    require(visited() == 1 && r.pendingDrawCount() == 1000 && visited() == 0, "Shown: looked at once");
    u = change(handles[6], REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT, 4, true);
    r.updateRetained(&u, 1);
    for (uint64_t i = 0; i < NativeResources::retainedSettleFrames; ++i)
      require(visited() == 1 && r.pendingDrawCount() == 1000, "Moved: looked at until it has settled");
    require(visited() == 0 && r.staticDrawCount() == 1000, "And back in the set");
    material(r, 2, 0, 1, 1);
    require(visited() == 10 && r.retainedStatistics().resolved == 10 && visited() == 0,
            "A new material: those that wear it resolve again");
    quad(r, 11, red);
    require(visited() == 10 && visited() == 0, "A new mesh: its instances");
    r.destroyMesh(other);
    require(visited() == 10 && r.pendingDrawCount() == 990, "A mesh gone draws nothing");
    quad(r, 11, blue);
    require(visited() == 10 && r.pendingDrawCount() == 1000 && visited() == 0, "And back");
    // A mod's material goes on to its whole textures: only what wears it.
    r.addModMaterial(2, material(r, 3, 1, 1, 0));
    require(visited() == 1000 && visited() == 0, "Another set of mod materials: all of them, once");
    const auto streamed = material(r, 3, 1, 1, .5f);
    r.updateModMaterial(2, streamed);
    require(visited() == 10 && visited() == 0, "One mod material streamed in: its instances");
    require(r.retained(handles[100])->records[0].material->tint[2] == .5f, "They wear the new one");
    r.destroyRetained(handles.data(), 1);
    require(visited() == 0 && r.pendingDrawCount() == 999, "Removed: nothing to look at");
    // Told who is made from what was replaced.
    std::vector<uint64_t> told;
    r.trackRetained(handles[200], true);
    quad(r, 11, red);
    r.takeDisturbed(told);
    require(told == std::vector<uint64_t>{handles[200]}, "A tracked instance's mesh was replaced");
    visited();
    r.takeDisturbed(told);
    require(told.empty(), "Told once");
    // An identity a scene instance has, drawn by the host first.
    remixapi_InstanceIdentityEXT identity{};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.instanceId = 9;
    identity.rasterVisible = 1;
    auto info = instance(mesh, 1);
    info.pNext = &identity;
    const uint64_t kept = r.createRetained(info);
    require(visited() == 1 && visited() == 0 && r.staticDrawCount() == 1000, "It settles like others");
    rejected([&] { r.drawInstance(info); });
    r.finishFrame();
    r.drawInstance(info);
    r.drawRetained(nullptr);
    require(r.staticDrawCount() == 999 && r.pendingDrawCount() == 1000, "The first draw of a frame has the identity");
    require(visited() == 1 && r.staticDrawCount() == 1000 && visited() == 0, "The next frame it draws again");
    u = change(kept, REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT, 0, false);
    r.updateRetained(&u, 1);
    rejected([&] { r.drawInstance(info); });
    require(r.pendingDrawCount() == 1000 && visited() == 1, "Hidden after the replay: this frame drew it");
    r.drawInstance(info);
    u.visible = true;
    r.updateRetained(&u, 1);
    visited();
    // Its mesh's users are forgotten with them: a long game, few instances.
    for (int i = 0; i < 5000; ++i) {
      const uint64_t handle = r.createRetained(instance(mesh, 1));
      r.destroyRetained(&handle, 1);
    }
    require(visited() == 0 && r.pendingDrawCount() == 1000, "Come and gone between two frames");
  }

  // Close to 65536 draws, who comes first decides: the table's order, as ever.
  void limit() {
    NativeResources r;
    r.setPersistentStatic(true);
    r.setRetainedValidation(true);
    const auto mesh = quad(r, 10, material(r, 1, 1, 0, 0));
    std::vector<uint64_t> handles;
    for (int i = 0; i < 65530; ++i)
      handles.push_back(r.createRetained(instance(mesh, 0)));
    r.drawRetained(nullptr);
    r.finishFrame();
    for (int i = 0; i < 10; ++i)
      handles.push_back(r.createRetained(instance(mesh, 0)));
    for (int i = 0; i < 3; ++i) {
      r.drawInstance(instance(mesh, 0));
      r.drawRetained(nullptr);
      require(r.pendingDrawCount() == 65536 && r.retainedStatistics().overCapacity == 5, "The limit holds");
      r.finishFrame();
    }
    r.destroyRetained(handles.data(), 100);
    r.drawRetained(nullptr);
    require(r.pendingDrawCount() == 65440 && !r.retainedStatistics().overCapacity, "Room again");
    r.finishFrame();
    r.drawRetained(nullptr);
    require(!r.retainedStatistics().visited && !r.retainedStatistics().mismatches, "And at rest");
  }
} // namespace

int main() {
  visits();
  limit();
  for (uint32_t seed = 1; seed <= 24; ++seed)
    randomised(seed, seed % 2);
  std::puts("Replays that look only at what changed draw what whole walks draw");
}
