// The persistent static set (rtx.native.scene.persistentStatic) against the
// rebuild path: one retained scene, traced every frame by a pipeline that keeps
// the static set's tables and by one that rebuilds everything from the draw
// list, must produce identical trace frames, surface tables, TLAS inputs,
// signatures, descriptors and temporal fields, through updates, visibility
// changes, destroys, mesh and material replacement, dynamic/static
// transitions, history resets and uncommitted frames. CPU only: the mesh
// views are stand-ins with addresses derived from their content.
#include "pathtrace/frame_tables.h"
#include "platform/perf_zones.h"
#include "platform/render_thread.h"
#include "scene/fixtures.h"
#include "scene/static_scene.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>

using namespace remix;
using namespace remix::test;

namespace {
  struct FakeBuffer {
    uint64_t address = 0;
  };
  struct FakeGroup {
    uint32_t surface = 0;
    uint64_t indices = 0, triangleMap = 0;
  };
  struct FakeGeometry {
    std::unique_ptr<FakeBuffer> input;
    std::shared_ptr<FakeBuffer> accel;
    std::vector<uint64_t> indexOffsets;
    std::vector<FakeGroup> groups;
    uint64_t fingerprint = 0, revision = 1;
    float diagonal = 1;
    std::array<float, 3> buildLow{}, buildHigh{};
    bool deform = false;
    std::vector<uint64_t> shells; // SCCR shell data per surface (sized: eligible; 0: not built)
  };
  struct FakeView {
    std::shared_ptr<FakeGeometry> geometry;
    std::vector<std::shared_ptr<FakeBuffer>> vertices;
    uint64_t fingerprint = 0, contentDigest = 0;
  };
  uint64_t mix(std::initializer_list<uint64_t> values) {
    uint64_t h = 1469598103934665603ull;
    for (const uint64_t v : values)
      h = scene::hashBytes(&v, sizeof(v), h);
    return h;
  }
  // The tracer's view lookup, with addresses from (mesh, opacity key).
  struct FakeEnv {
    using View = FakeView;
    using VertexTable = scene::TemporalTable<std::shared_ptr<FakeBuffer>>;
    using Span = scene::TraceFrame::InstanceList::ConstSpan;
    std::map<std::pair<const scene::Mesh *, std::string>, std::unique_ptr<FakeView>> views;
    std::map<const scene::Mesh *, uint64_t> compactions;
    uint64_t conversions = 0;
    static std::string opaque(Span instance) {
      std::vector<std::string> keys(instance[0].draw.mesh->surfaces.size());
      for (const auto &surface : instance)
        keys[surface.draw.surfaceIndex] = surface.opacity->key;
      std::string out;
      for (const auto &key : keys)
        out += key;
      return out;
    }
    uint64_t accel(const scene::Mesh *mesh, const std::string &key) {
      return mix({uint64_t(uintptr_t(mesh)), scene::fastHash(key.data(), key.size()), compactions[mesh], 3});
    }
    void resolveViews(const std::vector<Span> &instances, std::vector<const FakeView *> &out) {
      out.clear();
      for (const auto instance : instances) {
        const auto *mesh = instance[0].draw.mesh.get();
        auto key = std::make_pair(mesh, opaque(instance));
        auto &view = views[key];
        if (!view) {
          ++conversions;
          view = std::make_unique<FakeView>();
          const uint64_t seed = mix({uint64_t(uintptr_t(mesh)), scene::fastHash(key.second.data(), key.second.size())});
          auto geometry = std::make_shared<FakeGeometry>();
          geometry->input = std::make_unique<FakeBuffer>(FakeBuffer{mix({seed, 1}) & ~0xffffull});
          geometry->accel = std::make_shared<FakeBuffer>(FakeBuffer{accel(mesh, key.second)});
          geometry->fingerprint = mix({seed, 2});
          for (uint32_t s = 0; s < mesh->surfaces.size(); ++s)
            geometry->indexOffsets.push_back(64ull * s);
          // One group per surface, two where a partition is mixed.
          size_t cursor = 0;
          for (uint32_t s = 0; s < mesh->surfaces.size(); ++s) {
            const char kind = key.second[cursor];
            const size_t triangles = mesh->surfaces[s]->indices.size() / 3;
            const size_t length = kind == 2 ? 1 + (triangles + 7) / 8 : 1;
            cursor += length;
            if (kind == 2) {
              geometry->groups.push_back({s, 4096 + s * 128ull, 8192 + s * 128ull});
              geometry->groups.push_back({s, 4096 + s * 128ull + 64, 8192 + s * 128ull + 64});
            } else {
              geometry->groups.push_back({s, 4096 + s * 128ull, 0});
            }
          }
          geometry->diagonal = float(mesh->surfaces.size());
          view->geometry = geometry;
          for (uint32_t s = 0; s < mesh->surfaces.size(); ++s)
            view->vertices.push_back(std::make_shared<FakeBuffer>(FakeBuffer{mix({seed, 100 + s})}));
          view->fingerprint = mix({seed, 5});
          view->contentDigest = mix({seed, 6});
        }
        out.push_back(view.get());
      }
    }
    bool findViews(const std::vector<Span> &instances, std::vector<const FakeView *> &out) {
      out.clear();
      for (const auto instance : instances) {
        const auto found = views.find({instance[0].draw.mesh.get(), opaque(instance)});
        if (found == views.end())
          return false;
        out.push_back(found->second.get());
      }
      return true;
    }
    std::shared_ptr<const void> owner(const FakeView &view, uint32_t surface) const {
      return view.vertices.at(surface);
    }
    static uint64_t shellAddress(const FakeView &view, uint32_t surface, bool &eligible) {
      eligible = surface < view.geometry->shells.size();
      return eligible ? view.geometry->shells[surface] : 0;
    }
    [[noreturn]] void tooManyObjects() const { throw std::runtime_error("too many descriptors"); }
    // A BLAS compaction: the mesh's views move.
    std::vector<const void *> compact(const scene::Mesh *mesh) {
      ++compactions[mesh];
      std::vector<const void *> moved;
      for (auto &[key, view] : views)
        if (key.first == mesh) {
          view->geometry->accel = std::make_shared<FakeBuffer>(FakeBuffer{accel(mesh, key.second)});
          moved.push_back(view->geometry.get());
        }
      return moved;
    }
  };

  // One tracer: its temporal history, opacity cache and frame tables.
  struct Pipeline {
    bool persistent = false;
    bool reuse = true, digest = true; // the digest is for tests, off in a game
    scene::StaticScene statics;
    scene::OpacityCache opacity;
    scene::SurfaceEmissionCache emission;
    scene::TemporalHistory history;
    FakeEnv::VertexTable previous, pending;
    FakeEnv env;
    trace::FrameTables<FakeEnv> tables;
    WorkerPool workers{2};
    uint64_t serial = 0;
    std::vector<std::shared_ptr<const void>> retired;
    scene::TraceFrame frame;
    trace::SceneSignature signature, last;
    bool changed = false;
    scene::TemporalEpoch epoch{};
    bool filterEmission = false;
    std::vector<scene::TraceFrame::Surface> traced; // the frame's instances with the set's, in trace order
    std::vector<scene::TraceFrame::Emitter> emitters; // the frame's with the set's, in trace order
    std::string validation;

    void prepare(NativeResources &resources) {
      frame = scene::prepareSceneFrame(resources, persistent ? &statics : nullptr, opacity, &workers, false, 0.25,
                                       filterEmission, emission);
      emitters = scene::mergedEmitters(frame, persistent ? &statics : nullptr, filterEmission);
      // The traced instances before the tables consume them.
      traced.clear();
      std::vector<std::vector<scene::TraceFrame::Surface>> instances;
      if (frame.staticUnits)
        for (const uint32_t slot : statics.order())
          if (!statics.units()[slot].singular)
            instances.push_back(statics.units()[slot].surfaces);
      for (const auto instance : frame.instances)
        instances.emplace_back(instance.begin(), instance.end());
      std::stable_sort(instances.begin(), instances.end(), [](const auto &a, const auto &b) {
        return std::tie(a[0].draw.classification, a[0].draw.instanceId, a[0].draw.instanceIndex) <
               std::tie(b[0].draw.classification, b[0].draw.instanceId, b[0].draw.instanceIndex);
      });
      for (const auto &instance : instances)
        traced.insert(traced.end(), instance.begin(), instance.end());
      history.begin(epoch, 7, 64, 64);
      pending.clear();
      history.setFallback(&statics);
      const trace::FrameTables<FakeEnv>::Inputs in{frame,   &statics, history, previous, pending,
                                                   workers, ++serial, reuse,   digest,   4096};
      tables.build(env, in);
      validation = tables.validate(env, in);
      signature = {};
      tables.signature(signature);
      changed = !signature.equal(last);
      last = signature;
    }
    void commit() {
      history.commit();
      statics.committed(serial, retired);
      retired.clear();
      previous = std::move(pending);
      pending = {};
    }
    void compact(const scene::Mesh *mesh) {
      for (const void *geometry : env.compact(mesh))
        tables.compacted(geometry);
    }
  };

  bool sameDraw(const scene::Draw &a, const scene::Draw &b) {
    return a.mesh == b.mesh && a.surface == b.surface && a.material == b.material && a.model == b.model &&
           a.instanceId == b.instanceId && a.instanceIndex == b.instanceIndex && a.surfaceIndex == b.surfaceIndex &&
           a.classification == b.classification && a.decal == b.decal && a.blend.enabled == b.blend.enabled &&
           a.doubleSided == b.doubleSided && a.bones == b.bones;
  }

  void compare(const Pipeline &a, const Pipeline &b, int frame) {
    char where[64];
    std::snprintf(where, sizeof(where), "frame %d", frame);
    auto check = [&](bool value, const char *what) {
      if (!value) {
        std::fprintf(stderr, "Static scene test failed at %s: %s\n", where, what);
        std::exit(1);
      }
    };
    check(a.emitters.size() == b.emitters.size(), "emitter count");
    for (size_t i = 0; i < a.emitters.size(); ++i) {
      const auto &x = a.emitters[i], &y = b.emitters[i];
      check(x.light == y.light && x.layout == y.layout && x.animated == y.animated, "emitter");
    }
    check(a.traced.size() == b.traced.size(), "traced surface count");
    for (size_t i = 0; i < a.traced.size(); ++i) {
      const auto &x = a.traced[i], &y = b.traced[i];
      check(sameDraw(x.draw, y.draw), "traced draw");
      check(x.uv == y.uv && x.animationFrame == y.animationFrame, "traced UVs");
      check(x.opacity->key == y.opacity->key, "opacity partition");
    }
    const auto &p = a.tables, &q = b.tables;
    const auto optics = p.sheetMaterials();
    check(optics == q.sheetMaterials(), "descriptor-indexed sheet optics");
    check(p.surfaceCount() == q.surfaceCount(), "surface table size");
    for (size_t i = 0; i < p.surfaceCount(); ++i) {
      check(!std::memcmp(&p.surface(i), &q.surface(i), sizeof(trace::TraceSurface)), "surface table entry");
      const auto &surface = p.surface(i);
      if (surface.material[0] & trace::measuredSheetMaterialFlag)
        check(surface.textureState[0] < optics.size() && optics[surface.textureState[0]].parameters[1] > 0,
              "measured surface addresses its material's optical data");
    }
    check(p.primaryCount() == q.primaryCount(), "primary draw count");
    for (size_t i = 0; i < p.primaryCount(); ++i) {
      const auto &x = p.primary(i), &y = q.primary(i);
      check(x.model == y.model && x.surfaceIndex == y.surfaceIndex && x.count == y.count && x.blended == y.blended,
            "primary draw");
    }
    check(p.staticInputs() == q.staticInputs(), "static TLAS inputs");
    check(p.dynamicInputs() == q.dynamicInputs(), "dynamic TLAS inputs");
    check(p.staticBytes() == q.staticBytes(), "SHARC static geometry");
    check(p.dynamicBytes() == q.dynamicBytes(), "SHARC dynamic geometry");
    check(p.requestCount() == q.requestCount(), "descriptor count");
    for (size_t i = 0; i < p.requestCount(); ++i)
      check(p.request(i) == q.request(i), "descriptor");
    check(p.flags() == q.flags(), "surface flags");
    check(p.geometryDigest() == q.geometryDigest(), "geometry digest");
    check(p.reuseSignature() == q.reuseSignature(), "PBR reuse signature");
    check(p.instanceCount() == q.instanceCount(), "instance count");
    check(a.signature.bytes() == b.signature.bytes(), "scene signature bytes");
    check(a.signature.equal(b.signature) && b.signature.equal(a.signature), "segmented signature comparison");
    check(a.changed == b.changed, "scene change detection");
    check(a.validation.empty(), a.validation.c_str());
  }

  remixapi_MeshHandle twoSurfaces(NativeResources &r, uint64_t hash, remixapi_MaterialHandle first,
                                  remixapi_MaterialHandle second, float offset = 0) {
    remixapi_HardcodedVertex vertices[4] = {};
    const float positions[4][3] = {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}};
    for (int i = 0; i < 4; ++i) {
      std::copy_n(positions[i], 3, vertices[i].position);
      vertices[i].position[0] += offset;
      vertices[i].color = 0xffffffff;
      vertices[i].texcoord[0] = i == 1 || i == 2 ? .9f : .1f;
      vertices[i].texcoord[1] = .5f;
    }
    const uint32_t a[] = {0, 1, 2}, b[] = {0, 2, 3};
    remixapi_MeshInfoSurfaceTriangles surfaces[2] = {};
    surfaces[0] = {vertices, 4, a, 3, {}, {}, first};
    surfaces[1] = {vertices, 4, b, 3, {}, {}, second};
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = hash;
    info.surfaces_values = surfaces;
    info.surfaces_count = 2;
    remixapi_MeshHandle result;
    r.createMesh(info, result);
    return result;
  }

  // Two triangles over the left (opaque) and right (cut out) texel of a 2x1
  // texture: a mixed opacity partition, two geometry groups.
  remixapi_MeshHandle cutout(NativeResources &r, uint64_t hash, remixapi_MaterialHandle material) {
    remixapi_HardcodedVertex vertices[6] = {};
    const float positions[6][3] = {{0, 0, 1}, {1, 0, 1}, {0, 1, 1}, {2, 0, 1}, {3, 0, 1}, {2, 1, 1}};
    const float u[6] = {.2f, .3f, .2f, .7f, .8f, .7f};
    for (int i = 0; i < 6; ++i) {
      std::copy_n(positions[i], 3, vertices[i].position);
      vertices[i].color = 0xffffffff;
      vertices[i].texcoord[0] = u[i];
      vertices[i].texcoord[1] = .5f;
    }
    const uint32_t indices[] = {0, 1, 2, 3, 4, 5};
    remixapi_MeshInfoSurfaceTriangles surface = {};
    surface.vertices_values = vertices;
    surface.vertices_count = 6;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = material;
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = hash;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle result;
    r.createMesh(info, result);
    return result;
  }

  void texture(NativeResources &r, uint64_t hash, const uint8_t *pixels, uint32_t width) {
    remixapi_TextureInfo info{};
    info.hash = hash;
    info.format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
    info.width = width;
    info.height = info.depth = info.mipLevels = 1;
    info.data = pixels;
    info.dataSize = 4 * width;
    remixapi_TextureHandle handle;
    r.createTexture(info, handle);
  }

  remixapi_MaterialHandle pbr(NativeResources &r, uint64_t hash, const char *maps, float roughness) {
    const auto path = std::filesystem::path(maps);
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.roughnessConstant = roughness;
    opaque.metallicConstant = .3f;
    opaque.roughnessTexture = opaque.metallicTexture = path.c_str();
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.hash = hash;
    info.pNext = &opaque;
    info.albedoTexture = info.normalTexture = path.c_str();
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    return handle;
  }

  remixapi_MaterialHandle emissive(NativeResources &r, uint64_t hash) {
    const auto path = std::filesystem::path("0xa");
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.hash = hash;
    info.pNext = &opaque;
    info.emissiveColorConstant = {1, .5f, .25f};
    info.emissiveTexture = path.c_str();
    info.emissiveIntensity = 3;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    return handle;
  }

  remixapi_InstanceInfo placed(remixapi_MeshHandle mesh, float x, float y = 0) {
    auto info = instance(mesh, 0);
    info.transform.matrix[0][3] = x;
    info.transform.matrix[1][3] = y;
    return info;
  }

  remixapi_SceneInstanceChangeEXT moveTo(uint64_t handle, float x) {
    remixapi_SceneInstanceChangeEXT u = {};
    u.instance = handle;
    u.fields = REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT;
    u.transform.matrix[0][0] = u.transform.matrix[1][1] = u.transform.matrix[2][2] = 1;
    u.transform.matrix[0][3] = x;
    return u;
  }

  remixapi_SceneInstanceChangeEXT show(uint64_t handle, bool visible) {
    remixapi_SceneInstanceChangeEXT u = {};
    u.instance = handle;
    u.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
    u.visible = visible;
    return u;
  }

  // The scene, driven identically into every NativeResources it is given.
  struct Scene {
    remixapi_MaterialHandle red{}, green{}, cut{}, rough{}, glow{};
    remixapi_MeshHandle a{}, b{}, c{}, d{}, e{}, f{};
    std::vector<uint64_t> handles;

    void create(NativeResources &r) {
      const uint8_t white[] = {255, 255, 255, 255}, halves[] = {255, 255, 255, 255, 255, 255, 255, 0};
      texture(r, 0xa, white, 1);
      texture(r, 0xb, halves, 2);
      red = material(r, 1, 1, 0, 0);
      green = material(r, 2, 0, 1, 0);
      cut = material(r, 3, 1, 1, 1, 1, std::filesystem::path("0xb").c_str(), 4);
      rough = pbr(r, 4, "0xa", .7f);
      glow = emissive(r, 5);
      a = quad(r, 10, red);
      b = quad(r, 11, green);
      c = cutout(r, 12, cut);
      d = quad(r, 13, rough);
      e = quad(r, 14, glow);
      f = twoSurfaces(r, 15, red, rough);
      for (int i = 0; i < 6; ++i)
        handles.push_back(r.createRetained(placed(a, float(i))));
      handles.push_back(r.createRetained(placed(b, 0, 1)));
      auto cutInfo = placed(c, 0, 2);
      cutInfo.doubleSided = 1;
      handles.push_back(r.createRetained(cutInfo));
      handles.push_back(r.createRetained(placed(d, 1, 2)));
      handles.push_back(r.createRetained(placed(e, 2, 2))); // emissive: traced as a frame draw
      handles.push_back(r.createRetained(placed(f, 3, 2)));
      // GPU instancing: three instances, one of them singular.
      remixapi_Transform locals[3] = {};
      for (int i = 0; i < 3; ++i) {
        locals[i].matrix[0][0] = locals[i].matrix[1][1] = locals[i].matrix[2][2] = i == 1 ? 0.f : 1.f;
        locals[i].matrix[1][3] = float(i) + 5;
      }
      remixapi_InstanceInfoGpuInstancingEXT instancing = {};
      instancing.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT;
      instancing.instanceTransforms_values = locals;
      instancing.instanceTransforms_count = 3;
      auto info = placed(f, 4, 4);
      info.pNext = &instancing;
      handles.push_back(r.createRetained(info));
    }

    // Frame-local draws: a dynamic identity, and a legacy (identity-less) draw.
    void local(NativeResources &r, int frame, bool staticLocal) {
      remixapi_InstanceIdentityEXT identity = {};
      identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      identity.instanceId = 777;
      identity.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
      identity.rasterVisible = 1;
      auto info = placed(a, -3, float(frame % 5));
      info.pNext = &identity;
      r.drawInstance(info);
      r.drawInstance(placed(b, -4));
      if (staticLocal) {
        remixapi_InstanceIdentityEXT fixed = identity;
        fixed.instanceId = 555;
        fixed.classification = REMIXAPI_INSTANCE_STATIC_EXT;
        auto still = placed(d, -5);
        still.pNext = &fixed;
        r.drawInstance(still);
      }
    }

    // Changes before frame's replay. Returns false to skip the replay.
    bool before(NativeResources &r, int frame) {
      switch (frame) {
      case 2: {
        const auto u = show(handles[3], false);
        r.updateRetained(&u, 1);
        break;
      }
      case 4: {
        const auto u = show(handles[3], true);
        r.updateRetained(&u, 1);
        break;
      }
      case 5: {
        r.destroyRetained(&handles[4], 1);
        handles.push_back(r.createRetained(placed(a, 9, 9)));
        break;
      }
      case 6: {
        // Mesh replacement: new vertices under the same hash.
        remixapi_HardcodedVertex vertices[4] = {};
        for (int i = 0; i < 4; ++i) {
          vertices[i].position[0] = float(i & 1) + .25f;
          vertices[i].position[1] = float(i >> 1);
          vertices[i].position[2] = 1;
          vertices[i].color = 0xffffffff;
        }
        const uint32_t indices[] = {0, 1, 2, 1, 3, 2};
        remixapi_MeshInfoSurfaceTriangles surface = {vertices, 4, indices, 6, {}, {}, green};
        remixapi_MeshInfo info = {};
        info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
        info.hash = 11;
        info.surfaces_values = &surface;
        info.surfaces_count = 1;
        remixapi_MeshHandle handle;
        r.createMesh(info, handle);
        break;
      }
      case 7:
        red = material(r, 1, .5f, 0, 0); // Material replacement.
        break;
      case 10:
      case 13: {
        remixapi_MaterialInfoTranslucentEXT optical{};
        optical.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
        optical.refractiveIndex = 1.5f;
        optical.transmittanceColor = {.25f, .5f, 1};
        optical.transmittanceMeasurementDistance = 1;
        optical.thinWallThickness_hasvalue = 1;
        optical.thinWallThickness_value = frame == 10 ? .25f : .5f;
        remixapi_MaterialInfo info{};
        info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
        info.hash = 1;
        info.pNext = &optical;
        r.createMaterial(info, red);
        break;
      }
      case 17:
        red = material(r, 1, .5f, 0, 0);
        break;
      case 8:
      case 9: {
        const auto u = moveTo(handles[5], float(frame)); // Demoted to dynamic until it settles.
        r.updateRetained(&u, 1);
        break;
      }
      case 11:
        return false; // No replay: the static set is not drawn.
      case 14:
        r.destroyMesh(c); // Its instance resolves nothing...
        break;
      case 15:
        c = cutout(r, 12, cut); // ...until the mesh returns.
        break;
      case 16: {
        auto info = placed(b, 0, 1);
        info.doubleSided = 1; // A re-description.
        r.updateRetained(handles[6], info);
        break;
      }
      case 21:
        r.replaceModMaterials({{2, red}}); // A mod material replacement.
        break;
      case 23:
        r.clearModMaterials();
        break;
      default:
        break;
      }
      return true;
    }

    // Changes after the frame's replay (the replay's draws stay as drawn).
    void after(NativeResources &r, int frame) {
      if (frame == 19) {
        r.destroyRetained(&handles[1], 1);
        const auto u = show(handles[2], false);
        r.updateRetained(&u, 1);
      }
      if (frame == 20) {
        const auto u = show(handles[2], true);
        r.updateRetained(&u, 1);
      }
    }
  };

  // expandStatic reproduces the draw list of a replay without the set.
  void compareDrawLists(const NativeResources &expanded, const NativeResources &legacy, int frame) {
    const auto &x = expanded.draws(), &y = legacy.draws();
    bool same = x.size() == y.size();
    for (size_t i = 0; same && i < x.size(); ++i)
      same = x[i].instanceId == y[i].instanceId && x[i].instanceIndex == y[i].instanceIndex &&
             x[i].surfaceIndex == y[i].surfaceIndex && x[i].classification == y[i].classification &&
             x[i].model == y[i].model && x[i].doubleSided == y[i].doubleSided;
    if (!same) {
      std::fprintf(stderr, "Static scene test failed at frame %d: expanded draw list differs from replay\n", frame);
      std::exit(1);
    }
  }

  void sequence() {
    NativeResources resources, legacy;
    Scene scene, legacyScene;
    camera(resources);
    camera(legacy);
    scene.create(resources);
    legacyScene.create(legacy);
    resources.setPersistentStatic(true);
    Pipeline kept, rebuilt;
    kept.persistent = true;
    uint64_t reused = 0, rebuiltSurfaces = 0, unitFrames = 0, layouts = 0, temporal = 0, emitterFrames = 0;
    uint64_t mixedGroups = 0;
    for (int frame = 0; frame < 270; ++frame) {
      if (frame == 17 || frame == 18)
        resources.setPersistentStatic(frame == 18); // Off for a frame: a new epoch after.
      const bool replay = scene.before(resources, frame);
      legacyScene.before(legacy, frame);
      if (replay) {
        resources.drawRetained(nullptr);
        legacy.drawRetained(nullptr);
      }
      scene.local(resources, frame, frame == 12);
      legacyScene.local(legacy, frame, frame == 12);
      scene.after(resources, frame);
      legacyScene.after(legacy, frame);
      if (frame == 10)
        kept.epoch.reset = rebuilt.epoch.reset = 1; // A history reset.
      kept.filterEmission = rebuilt.filterEmission = frame >= 30; // Animated emission layouts.
      if (frame == 13 || frame == 27) {
        // BLAS compaction moves a mesh's acceleration structure.
        const auto *mesh = resources.retained(scene.handles[8])->mesh.get();
        kept.compact(mesh);
        rebuilt.compact(mesh);
      }
      kept.prepare(resources);
      resources.expandStatic();
      compareDrawLists(resources, legacy, frame);
      rebuilt.prepare(resources);
      compare(kept, rebuilt, frame);
      if (kept.frame.staticUnits) {
        const auto &s = kept.tables.statistics();
        reused += s.staticReused;
        rebuiltSurfaces += s.staticRebuilt;
        layouts += s.relayouts;
        temporal += s.temporalSurfaces;
        ++unitFrames;
        emitterFrames += !kept.statics.emitting().empty() && !kept.emitters.empty();
        for (size_t i = 0; i < kept.tables.prefixSurfaces(); ++i)
          mixedGroups += kept.tables.surface(i).triangleMap != 0;
        require(frame < 28 || frame == 249 || frame == 250 || s.relayouts == 0,
                "A frame without static changes laid the prefix out again");
      }
      require(frame != 3 || kept.frame.staticUnits, "Static set unused on a quiet frame");
      require(frame != 12 || !kept.frame.staticUnits, "A frame-local static instance was not traced from draws");
      require(frame != 3 || kept.tables.statistics().staticRebuilt == 0, "A quiet frame rebuilt static surfaces");
      if (frame != 9) { // An uncommitted frame.
        kept.commit();
        rebuilt.commit();
      }
      resources.finishFrame();
      legacy.finishFrame();
    }
    std::printf("unit frames %llu, layouts %llu, reused %llu, rebuilt %llu, temporal %llu, emitter frames %llu\n",
                (unsigned long long)unitFrames, (unsigned long long)layouts, (unsigned long long)reused,
                (unsigned long long)rebuiltSurfaces, (unsigned long long)temporal, (unsigned long long)emitterFrames);
    require(reused > rebuiltSurfaces * 10, "Static surfaces were not kept");
    require(unitFrames >= 260, "The static set was not traced from its units");
    require(layouts >= 10 && layouts <= 40, "Unexpected number of prefix layouts");
    require(temporal > 0 && emitterFrames >= 250 && mixedGroups > 0, "Scenario coverage");
    const auto &settled = *resources.retained(scene.handles[5]);
    require(settled.member && !settled.moving, "A settled instance did not return to the static set");
  }

  // Asynchronous presentation: the same scene, each frame published
  // (publishFrame) into a second NativeResources that a render thread traces
  // while the next frame's API calls run. The tracer's copy syncs from the
  // replica: it must trace exactly what the rebuild path traces from the
  // published draw list, and the replica's expanded draw list must be the
  // replay without the set.
  void published() {
    NativeResources resources, legacy, frame;
    Scene scene, legacyScene;
    camera(resources);
    camera(legacy);
    scene.create(resources);
    legacyScene.create(legacy);
    resources.setConcurrentConsumer(true);
    resources.setPersistentStatic(true);
    Pipeline kept, rebuilt;
    kept.persistent = true;
    RenderThread render;
    std::atomic<uint64_t> unitFrames{0};
    for (int f = 0; f < 270; ++f) {
      if (f == 17 || f == 18)
        resources.setPersistentStatic(f == 18);
      if (f == 60)
        resources.restartStatic(); // A presentation-mode switch.
      const bool replay = scene.before(resources, f);
      legacyScene.before(legacy, f);
      if (replay) {
        resources.drawRetained(nullptr);
        legacy.drawRetained(nullptr);
      }
      scene.local(resources, f, f == 12);
      legacyScene.local(legacy, f, f == 12);
      scene.after(resources, f);
      legacyScene.after(legacy, f);
      // The replay without the set, by value (legacy's next frame runs
      // concurrently with this one's render).
      std::vector<scene::Draw> replayed = legacy.draws();
      legacy.finishFrame();
      // A BLAS compaction of this mesh before the frame is traced.
      std::shared_ptr<scene::Mesh> compacted;
      if (f == 13 || f == 27)
        compacted = resources.retained(scene.handles[8])->mesh;
      render.wait(); // Present: the previous frame is complete.
      resources.publishFrame(frame);
      render.submit([&, f, compacted, replayed = std::move(replayed)] {
        if (f == 10)
          kept.epoch.reset = rebuilt.epoch.reset = 1;
        kept.filterEmission = rebuilt.filterEmission = f >= 30;
        if (compacted) {
          kept.compact(compacted.get());
          rebuilt.compact(compacted.get());
        }
        kept.prepare(frame);
        frame.expandStatic();
        const auto &x = frame.draws();
        bool same = x.size() == replayed.size();
        for (size_t i = 0; same && i < x.size(); ++i)
          same = x[i].instanceId == replayed[i].instanceId && x[i].instanceIndex == replayed[i].instanceIndex &&
                 x[i].surfaceIndex == replayed[i].surfaceIndex && x[i].classification == replayed[i].classification &&
                 x[i].model == replayed[i].model && x[i].doubleSided == replayed[i].doubleSided;
        if (!same) {
          std::fprintf(stderr, "Static scene test failed at published frame %d: replica draw list differs\n", f);
          std::exit(1);
        }
        rebuilt.prepare(frame);
        compare(kept, rebuilt, f);
        unitFrames += kept.frame.staticUnits;
        require(f != 3 || kept.frame.staticUnits, "Replica unused on a quiet frame");
        require(f != 12 || !kept.frame.staticUnits, "A frame-local static instance was not traced from draws");
        if (f != 9) {
          kept.commit();
          rebuilt.commit();
        }
        frame.finishFrame();
      });
    }
    render.wait();
    require(unitFrames >= 260, "The replica was not traced from its units");
  }

  // Retained table: membership, change lists, and draws kept out of the list.
  void membership() {
    NativeResources r;
    camera(r);
    auto red = material(r, 1, 1, 0, 0);
    auto mesh = quad(r, 2, red);
    const uint64_t first = r.createRetained(placed(mesh, 0)), second = r.createRetained(placed(mesh, 1));
    r.setPersistentStatic(true);
    r.drawRetained(nullptr);
    require(r.staticDrawn() && r.draws().empty() && r.staticDrawCount() == 2 && r.pendingDrawCount() == 2,
            "Static members stayed in the draw list");
    std::vector<uint64_t> changes;
    r.takeStaticChanges(changes);
    require(changes.size() == 2, "Joining members were not reported");
    r.finishFrame();
    r.drawRetained(nullptr);
    r.takeStaticChanges(changes);
    require(changes.empty(), "An unchanged replay reported changes");
    r.finishFrame();
    const auto hide = show(first, false);
    r.updateRetained(&hide, 1);
    r.drawRetained(nullptr);
    r.takeStaticChanges(changes);
    require(changes.size() == 1 && changes[0] == first && !r.retained(first)->member, "A hidden member stayed");
    // A change after the replay keeps what the replay drew.
    r.destroyRetained(&second, 1);
    require(!r.staticDrawn() && r.draws().size() == 1, "A destroy after the replay changed the frame");
    r.finishFrame();
    r.drawRetained(nullptr);
    r.takeStaticChanges(changes);
    require(changes.size() == 1 && changes[0] == second && r.staticDrawCount() == 0, "Destroyed member stayed");
    r.finishFrame();
    // A moved instance leaves the set (dynamic) until it settles.
    const auto visible = show(first, true);
    r.updateRetained(&visible, 1);
    const auto move = moveTo(first, 3);
    r.updateRetained(&move, 1);
    r.drawRetained(nullptr);
    require(r.draws().size() == 1 && r.draws()[0].classification == 1 && r.staticDrawCount() == 0,
            "A moving instance was kept static");
    r.finishFrame();
    for (uint64_t i = 0; i < NativeResources::retainedSettleFrames; ++i) {
      r.drawRetained(nullptr);
      r.finishFrame();
    }
    r.drawRetained(nullptr);
    require(r.staticDrawCount() == 1 && r.draws().empty(), "A settled instance did not rejoin");
    // Rebased replays bypass the set.
    r.finishFrame();
    const float origin[3] = {1, 0, 0};
    r.drawRetained(origin);
    require(!r.staticDrawn() && r.draws().size() == 1 && r.draws()[0].model[12] == 2, "A rebased replay kept the set");
    r.finishFrame();
    r.setPersistentStatic(false);
    r.drawRetained(nullptr);
    require(!r.staticDrawn() && r.draws().size() == 1, "The set outlived the setting");
  }

  // Segmented signatures compare exactly as their concatenated bytes.
  void signatures() {
    trace::SceneSignature a, b;
    const std::vector<uint8_t> bytes = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    a.head = {1, 2, 3};
    a.tailInstances = {4, 5, 6, 7, 8, 9};
    b.head = {1, 2};
    b.frame = {3, 4, 5, 6, 7, 8, 9};
    require(a.bytes() == bytes && b.bytes() == bytes && a.equal(b) && b.equal(a), "Split signatures differ");
    b.frame.back() = 0;
    require(!a.equal(b) && !b.equal(a), "Different signatures are equal");
    uint8_t records[4 * 8] = {};
    for (int i = 0; i < 32; ++i)
      records[i] = uint8_t(i);
    trace::SceneSignature c, d;
    c.prefixSurfaces = {records, 4, 8, 3};
    d.prefixSurfaces = {records, 4, 8, 3};
    require(c.equal(d), "A shared segment differs");
    d.prefixSurfaces = {};
    d.tailSurfaces = {0, 1, 2, 8, 9, 10, 16, 17, 18, 24, 25, 26};
    require(c.equal(d) && d.equal(c), "Strided and packed records differ");
  }

  void normalAnimation() {
    scene::Material material;
    material.normalEncoding = 5;
    material.scroll[0] = .1f;
    require(!trace::detail::hasScrollingNormals(material), "Missing normal map advanced animation");
    material.normalTexture = std::make_shared<scene::Texture>();
    require(trace::detail::hasScrollingNormals(material), "First normal layer did not animate");
    material.normalEncoding = 0;
    require(!trace::detail::hasScrollingNormals(material), "Ordinary normal encoding consumed scroll rates");
    material.normalEncoding = 5;
    material.scroll[0] = 0;
    material.scroll[5] = -.2f;
    require(!trace::detail::hasScrollingNormals(material), "Unused water layer advanced animation");
    material.scrollLayers = 3;
    require(trace::detail::hasScrollingNormals(material), "Third normal layer did not animate");
    material.scroll[5] = 0;
    require(!trace::detail::hasScrollingNormals(material), "Stationary water advanced animation");
    material.transmittanceScroll[0] = .25f;
    require(!trace::detail::hasScrollingTint(material), "Opaque tint metadata does not advance animation");
    material.transmission = true;
    material.transmittanceDistance = 1;
    material.thinWallThickness = .1f;
    require(!trace::detail::hasScrollingTint(material), "A missing tint texture does not advance animation");
    material.texture = std::make_shared<scene::Texture>();
    require(trace::detail::hasScrollingTint(material), "A measured textured sheet advances its tint clock");
    material.transmittanceScroll[0] = 0;
    require(!trace::detail::hasScrollingTint(material), "Stationary optical tint preserves the fixed clock");
  }
  // remixapi_InstanceInfoWoundCutEXT and remixapi_MaterialGradientMapEXT in
  // the surface table: each wounded surface's record after the frame's
  // surfaces (frame_tables.h woundFields), its instance never opaque in
  // traversal, and the gradient's parameters in the film's fields.
  void woundTables() {
    NativeResources r;
    camera(r);
    const uint8_t texels[] = {255, 255, 255, 255, 255, 255, 255, 255};
    texture(r, 0xc1, texels, 2);
    texture(r, 0xc2, texels, 2);
    texture(r, 0xc3, texels, 2);
    texture(r, 0xc9, texels, 2);
    const auto cutName = std::filesystem::path("0xc1"), albedoName = std::filesystem::path("0xc2"),
               gradientName = std::filesystem::path("0xc3"), burnName = std::filesystem::path("0xc9");
    remixapi_MaterialGradientMapEXT g{};
    g.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_GRADIENT_MAP_EXT;
    g.gradientTexture = gradientName.c_str();
    g.skinRow = 3;
    g.clothRow = 17;
    g.spriteOffset[0] = .5f;
    g.bloodColor = {.15f, 0, 0};
    g.bloodRange[0] = .1f;
    g.bloodRange[1] = .9f;
    g.burnTexture = burnName.c_str();
    g.burnStrength = .75f;
    remixapi_MaterialInfoOpaqueEXT o{};
    o.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    o.pNext = &g;
    o.albedoConstant = {1, 1, 1};
    o.opacityConstant = 1;
    o.alphaTestType = 7;
    remixapi_MaterialInfo m{};
    m.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    m.pNext = &o;
    m.hash = 0xc4;
    m.albedoTexture = albedoName.c_str();
    remixapi_MaterialHandle infected{};
    r.createMaterial(m, infected);
    // The same, fading out (opacity 1/2) and without a burn.
    remixapi_MaterialHandle faded{};
    g.burnTexture = nullptr;
    o.opacityConstant = .5f;
    m.hash = 0xca;
    r.createMaterial(m, faded);
    const auto plain = material(r, 0xc5, 1, 1, 1);
    const auto body = quad(r, 0xc6, infected), skinned = quad(r, 0xc7, plain, 0xffffffff, true),
               other = quad(r, 0xc8, faded);
    remixapi_InstanceInfoWoundCutEXT w{};
    w.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WOUND_CUT_EXT;
    w.cutTexture = cutName.c_str();
    for (auto &e : w.ellipsoids) {
      e.center = {1, 2, 3};
      e.axisX = {.5f, 0, 0};
      e.axisY = {0, .25f, 0};
      e.axisZ = {0, 0, 2};
    }
    w.ellipsoids[1].center = {0, 0, 1};
    w.mappingScale = 7;
    w.secondBlend = .25f;
    w.threshold = .95f;
    for (int i = 0; i < 4; ++i) {
      w.projectionScale[i] = .5f;
      w.projectionBias[i] = .5f;
      w.cutScaleBias[0][i] = w.cutScaleBias[1][i] = float(i);
    }
    remixapi_InstanceIdentityEXT identity{};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.pNext = &w;
    identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    remixapi_Transform bone{};
    bone.matrix[0][0] = bone.matrix[1][1] = bone.matrix[2][2] = 1;
    remixapi_InstanceInfoBoneTransformsEXT bones{};
    bones.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT;
    bones.pNext = &identity;
    bones.boneTransforms_values = &bone;
    bones.boneTransforms_count = 1;
    auto wounded = placed(body, 0);
    wounded.pNext = &identity;
    identity.instanceId = 1;
    r.drawInstance(wounded);
    auto wrapped = placed(skinned, 1);
    wrapped.pNext = &bones;
    identity.instanceId = 2;
    r.drawInstance(wrapped);
    r.drawInstance(placed(other, 2));
    Pipeline p;
    p.prepare(r);
    const auto &t = p.tables;
    require(t.surfaceCount() == 5, "Wound records: two after the three surfaces");
    size_t records = 0;
    for (size_t i = 0; i < 3; ++i) {
      const auto &surface = t.surface(i);
      const uint32_t index = surface.textureState[1];
      if (!index)
        continue;
      ++records;
      require(index >= 3 && index < 5, "Wound records: a record outside the records");
      const auto &record = t.surface(index);
      const bool rigid = surface.material[0] & scene::MaterialDecode::gradientMap;
      // An unskinned surface's bind pose is its vertices; a skinned one's
      // what its view uploaded (the stand-in views have none).
      require(record.previousVertices == (rigid ? surface.vertices : 0), "Wound records: bind pose");
      require(record.tint[0] == .5f && record.tint[3] == -.5f && record.uv[1] == .25f && record.uv[3] == -.5f &&
                  record.factor[2] == 2 && record.factor[3] == -6 && record.film[2] == 2 && record.film[3] == -2,
              "Wound records: ellipsoid rows");
      float scalars[3];
      std::memcpy(scalars, record.state, sizeof(scalars));
      require(scalars[0] == 7 && scalars[1] == .25f && scalars[2] == .95f, "Wound records: scalars");
      require(record.previousModel[0] == .5f && record.previousModel[4] == .5f && record.previousModel[9] == 1 &&
                  record.previousModel[15] == 3,
              "Wound records: projection and cut scale-bias");
      const auto &request = t.request(record.textureState[0]);
      require(request.kind == trace::DescriptorRequest::Albedo && request.material->texture->hash == 0xc1 &&
                  request.material->wrapU == 3,
              "Wound records: cut texture slot");
      if (rigid) {
        require(surface.film[0] == 0, "Gradient map: a film");
        const auto &gradient = t.request(surface.filmMaps[0] & 0xffffu);
        require(gradient.kind == trace::DescriptorRequest::Albedo && gradient.material->texture->hash == 0xc3 &&
                    gradient.material->wrapU == 0 && (surface.filmMaps[0] >> 16) == 0,
                "Gradient map: gradient slot");
        require(surface.filmMaps[1] == trace::detail::halfBits(.5f), "Gradient map: sprite offset");
        uint32_t rows;
        std::memcpy(&rows, &surface.film[1], 4);
        require(rows == (trace::detail::halfBits(3) | trace::detail::halfBits(17) << 16), "Gradient map: rows");
        // The burn: its slot + 1 and half strength in gradient[0].
        require((surface.gradient[0] >> 16) == trace::detail::halfBits(.75f) && (surface.gradient[0] & 0xffffu),
                "Gradient map: burn strength");
        const auto &burn = t.request((surface.gradient[0] & 0xffffu) - 1);
        require(burn.kind == trace::DescriptorRequest::Albedo && burn.material->texture->hash == 0xc9 &&
                    burn.material->wrapU == 1 && burn.material->wrapV == 1,
                "Gradient map: burn slot");
        // Its texture alpha is luminance: alpha arguments naming the texture read 1.
        require(((surface.state[0] >> 8) & 3u) != 1u && ((surface.state[0] >> 10) & 3u) != 1u,
                "Gradient map: texture alpha as coverage");
        require((surface.state[3] & 2u) == 0, "Gradient map: an opaque material blended");
      } else
        require(surface.gradient[0] == 0, "Wound records: a burn without a gradient map");
    }
    size_t fadedSurfaces = 0;
    // The faded gradient map: blended (and translucent) as any opaque material
    // below opacity 1, its tint's alpha the opacity, without a burn.
    for (size_t i = 0; i < 3; ++i) {
      const auto &surface = t.surface(i);
      if (!(surface.material[0] & scene::MaterialDecode::gradientMap) || surface.textureState[1])
        continue;
      ++fadedSurfaces;
      require(surface.tint[3] == .5f && (surface.state[3] & 2u) && (surface.state[3] & 32u) && surface.state[1] == 7,
              "Gradient map: fading");
      require(surface.gradient[0] == 0, "Gradient map: a burn without a burn texture");
    }
    require(fadedSurfaces == 1, "Gradient map: the faded surface");
    require(records == 2, "Wound records: a wounded surface without one");
    // Each record's vertices in the frame's wound vertices (vertex-wound.comp).
    require(t.woundRecords().first == 3 && t.woundRecords().second == 2 && t.woundVertices() == 8,
            "Wound records: range");
    const auto &firstRecord = t.surface(3), &secondRecord = t.surface(4);
    require(firstRecord.textureState[2] == 4 && secondRecord.textureState[2] == 4 &&
                firstRecord.textureState[3] + secondRecord.textureState[3] == 4 &&
                firstRecord.textureState[3] != secondRecord.textureState[3],
            "Wound records: vertex ranges");
    size_t noOpaque = 0;
    for (const auto &input : t.dynamicInputs())
      noOpaque += input.noOpaque;
    require(t.staticInputs().empty() && t.dynamicInputs().size() == 3 && noOpaque == 2,
            "Wound cut: traversal opacity or classification");
    // The wound is in the scene signature.
    const auto before = p.signature.bytes();
    r.finishFrame();
    w.threshold = .5f;
    identity.instanceId = 1;
    r.drawInstance(wounded);
    identity.instanceId = 2;
    r.drawInstance(wrapped);
    r.drawInstance(placed(other, 2));
    p.commit();
    p.prepare(r);
    require(p.signature.bytes() != before, "Wound cut: a change left the signature");
  }
} // namespace

// remixapi_InstanceInfoTexcoordTransformEXT: the texture's motion since the
// committed frame, in mesh UVs (motion vectors that follow the scroll).
void textureMotion() {
  scene::Draw draw;
  draw.material = std::make_shared<scene::Material>();
  draw.texcoord = {2, 1, .3f, 0};
  scene::TemporalHistory::SurfaceHistory previous(scene::Draw(draw), 0, {2, 1, .25f, 0});
  auto motion = [](uint32_t packed, unsigned axis) {
    const uint32_t h = packed >> (16 * axis) & 0xffffu;
    const float magnitude = std::ldexp(float((h & 0x3ffu) | 0x400u), int((h >> 10) & 31u) - 25);
    return (h & 0x7fffu) == 0 ? 0.f : h & 0x8000u ? -magnitude : magnitude;
  };
  // .05 in the scaled UVs, .025 in the mesh's; a wrapped offset is no motion.
  uint32_t packed = trace::detail::textureMotion(draw, {2, 1, .3f, 0}, previous);
  require(std::abs(motion(packed, 0) - .025f) < 1e-4f && motion(packed, 1) == 0, "Texture motion not in mesh UVs");
  packed = trace::detail::textureMotion(draw, {2, 1, .3f, 0},
                                        scene::TemporalHistory::SurfaceHistory(scene::Draw(draw), 0, {2, 1, 1.25f, 0}));
  require(std::abs(motion(packed, 0) - .025f) < 1e-4f, "A wrapped offset moved the texture a whole repeat");
  draw.texcoord = {2, 1, 0, 0};
  scene::TemporalHistory::SurfaceHistory still(scene::Draw(draw), 0, {2, 1, 0, 0});
  require(!trace::detail::textureMotion(draw, {2, 1, 0, 0}, still), "A still texture moved");
}

// SCCR shell data (frame_tables.h shellFields): a displaced surface on a
// geometry that takes shell data is marked (relief bit 17) and carries the
// address once built; a kept static unit takes both through readdress
// (Gpu::buildShells calls compacted) and matches the rebuild path. The other
// surface of the mesh (not displaced) and a mesh without shell data stay
// unmarked.
void shellTables() {
  NativeResources r;
  camera(r);
  scene::relief::Settings settings;
  settings.enabled = true;
  settings.cones = false;
  settings.diskCache = false;
  r.setReliefSettings(settings);
  const uint8_t height[16] = {0, 0, 0, 255, 128, 128, 128, 255, 255, 255, 255, 255, 64, 64, 64, 255};
  texture(r, 0x70, height, 4);
  const auto path = std::filesystem::path("0x70");
  remixapi_MaterialInfoOpaqueEXT opaque{};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {1, 1, 1};
  opaque.opacityConstant = 1;
  opaque.alphaTestType = 7;
  opaque.heightTexture = path.c_str();
  opaque.displaceIn = .05f;
  remixapi_MaterialInfo info{};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.pNext = &opaque;
  info.hash = 0x71;
  remixapi_MaterialHandle displaced;
  r.createMaterial(info, displaced);
  const auto plain = material(r, 0x73, 1, 0, 0);
  const auto mesh = twoSurfaces(r, 0x72, displaced, plain);
  const auto other = twoSurfaces(r, 0x74, displaced, plain, 4);
  r.createRetained(placed(mesh, 0));
  r.createRetained(placed(mesh, 2));
  r.createRetained(placed(other, 0, 3));
  r.setPersistentStatic(true);
  Pipeline kept, rebuilt;
  kept.persistent = true;
  constexpr uint64_t address = 0x5e110000;
  // Marks a mesh's views in both pipelines as Gpu::requestShells and
  // buildShells do, and moves the kept tables on.
  auto shells = [&](const scene::Mesh *target, std::vector<uint64_t> value) {
    for (auto *pipeline : {&kept, &rebuilt})
      for (auto &[key, view] : pipeline->env.views)
        if (key.first == target) {
          view->geometry->shells = value;
          pipeline->tables.compacted(view->geometry.get());
        }
  };
  const scene::Mesh *first = nullptr;
  uint64_t marked = 0, ready = 0;
  for (int frame = 0; frame < 8; ++frame) {
    r.drawRetained(nullptr);
    if (first && frame == 2)
      shells(first, {0, 0});
    if (first && frame == 5)
      shells(first, {address, 0});
    kept.prepare(r);
    r.expandStatic();
    if (!first)
      for (const auto &draw : r.draws())
        if (draw.material.get() && scene::displacedMaterial(*draw.material) && draw.model[12] == 0 &&
            draw.model[13] == 0) {
          first = draw.mesh.get();
          break;
        }
    rebuilt.prepare(r);
    compare(kept, rebuilt, 1000 + frame);
    require(kept.frame.staticUnits || frame == 0, "Shell test: the static set was not traced from its units");
    uint64_t frameMarked = 0, frameReady = 0;
    for (size_t i = 0; i < kept.tables.surfaceCount(); ++i) {
      const auto &surface = kept.tables.surface(i);
      if (surface.relief[0] & 1u << 17) {
        ++frameMarked;
        require((surface.relief[0] & 0xffffu) != 0, "Shell test: a marked surface has no relief field");
        frameReady += surface.shell == address;
      } else
        require(!surface.shell, "Shell test: an unmarked surface has shell data");
    }
    require(frame < 2 || frameMarked == 2, "Shell test: both displaced surfaces of the mesh are marked");
    require(frame >= 2 || frameMarked == 0, "Shell test: marked before the geometry takes shell data");
    require(frameReady == (frame >= 5 ? 2u : 0u), "Shell test: the built address reaches the kept tables");
    marked += frameMarked;
    ready += frameReady;
    kept.commit();
    rebuilt.commit();
    r.finishFrame();
  }
  require(first && marked == 12 && ready == 6, "Shell test: scenario coverage");
}

// Caller-identified static retained instances (InstanceIdentityEXT + STATIC_EXT,
// as SourcePT submits a map's BSP groups and static props) join the persistent
// static set and stay output-identical through transforms, identity changes,
// visibility, duplicate caller IDs, and transient mesh churn.
void callerIdentities() {
  NativeResources r;
  const auto matA = material(r, 0x810, 1, 0, 0);
  const auto matB = material(r, 0x811, 0, 1, 0);
  const auto meshA = twoSurfaces(r, 0x820, matA, matB);
  const auto meshB = quad(r, 0x821, matB, 2);
  auto makeInfo = [](remixapi_MeshHandle mesh, remixapi_InstanceIdentityEXT &id, float x) {
    auto info = placed(mesh, x);
    info.pNext = &id;
    return info;
  };
  remixapi_InstanceIdentityEXT id1{};
  id1.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
  id1.instanceId = 0x1001;
  id1.classification = REMIXAPI_INSTANCE_STATIC_EXT;
  id1.rasterVisible = 1;
  const uint64_t h1 = r.createRetained(makeInfo(meshA, id1, 0));

  remixapi_InstanceIdentityEXT id2 = id1;
  id2.instanceId = 0x1002;
  const uint64_t h2 = r.createRetained(makeInfo(meshB, id2, 4));

  // A second retained entry sharing id2 (dropped as duplicate while visible).
  remixapi_InstanceIdentityEXT idDup = id2;
  r.createRetained(makeInfo(meshB, idDup, 8));

  // A caller-identified dynamic retained entry stays out of the static set.
  remixapi_InstanceIdentityEXT idDyn = id1;
  idDyn.instanceId = 0x1003;
  idDyn.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
  r.createRetained(makeInfo(meshB, idDyn, 12));

  r.setPersistentStatic(true);
  Pipeline kept, rebuilt;
  kept.persistent = true;
  uint64_t reused = 0, unitFrames = 0;
  for (int frame = 0; frame < 10; ++frame) {
    // Transient mesh churn every frame must not perturb retained state.
    const auto temp = quad(r, 0x9000 + uint64_t(frame), matA, float(frame));
    r.drawInstance(placed(temp, float(frame) + 20));
    r.destroyMesh(temp);
    if (frame == 3) {
      // Transform update on a caller-identified static retained instance.
      remixapi_SceneInstanceChangeEXT change{};
      change.instance = h1;
      change.fields = REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT;
      change.transform.matrix[0][0] = change.transform.matrix[1][1] = change.transform.matrix[2][2] = 1;
      change.transform.matrix[0][3] = 3;
      r.updateRetained(&change, 1);
    } else if (frame == 5) {
      // Identity change on an existing handle via re-description.
      remixapi_InstanceIdentityEXT id{};
      id.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
      id.instanceId = 0x2001;
      id.classification = REMIXAPI_INSTANCE_STATIC_EXT;
      id.rasterVisible = 1;
      auto info = placed(meshA, 3);
      info.pNext = &id;
      r.updateRetained(h1, info);
    } else if (frame == 7) {
      // Hide h2 so hDup (same caller ID) becomes the active static member.
      remixapi_SceneInstanceChangeEXT change{};
      change.instance = h2;
      change.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
      change.visible = 0;
      r.updateRetained(&change, 1);
    }
    r.drawRetained(nullptr);
    kept.prepare(r);
    r.expandStatic();
    rebuilt.prepare(r);
    compare(kept, rebuilt, 2000 + frame);
    require(kept.frame.staticUnits, "Caller-identity static set was not active");
    unitFrames += kept.frame.staticUnits;
    reused += kept.tables.statistics().staticReused;
    kept.commit();
    rebuilt.commit();
    r.finishFrame();
  }
  require(unitFrames == 10 && reused > 0, "Caller-identity static set did not reuse surfaces");
}

// What the performance log is told of a frame: how much there was to do, why,
// and the parts it was done in.
struct Recorded {
  std::shared_ptr<const perf::ZoneTimes> times = perf::takeZones();
  uint64_t count(std::string_view name) const {
    for (const auto &c : times->counts)
      if (name == c.name)
        return c.value;
    return 0;
  }
  double milliseconds(std::string_view name) const {
    uint64_t all = 0;
    for (const auto &zone : times->zones)
      if (name == zone.name)
        all += zone.ticks;
    return tickMilliseconds(all);
  }
};

void recorded() {
  perf::recordZones();
  NativeResources r;
  camera(r);
  const auto red = material(r, 1, 1, 0, 0), blue = material(r, 3, 0, 0, 1);
  const auto mesh = quad(r, 2, red);
  std::vector<uint64_t> handles;
  for (int i = 0; i < 40; ++i)
    handles.push_back(r.createRetained(placed(mesh, float(i))));
  r.setPersistentStatic(true);
  Pipeline p;
  p.persistent = true;
  const auto frame = [&] {
    perf::takeZones();
    r.drawRetained(nullptr);
    p.prepare(r);
    p.commit();
    r.finishFrame();
    return Recorded();
  };
  auto f = frame();
  require(f.count("static surfaces new") == 40 && f.count("whole static list laid out again") == 1 &&
              f.count("static surfaces written") == 40 && f.count("surfaces in all") == 40,
          "A first frame writes everything");
  frame();
  f = frame();
  require(f.count("static surfaces new") == 0 && f.count("whole static list laid out again") == 0 &&
              f.count("static surfaces written") == 0 && f.count("surfaces in all") == 40,
          "An unchanged frame writes nothing");
  handles.push_back(r.createRetained(placed(mesh, 50)));
  f = frame();
  require(f.count("static surfaces new") == 1 && f.count("static surfaces written") == 1 &&
              f.count("whole static list laid out again") == 1 && f.count("static surfaces copied by that") == 41,
          "One more instance lays all of them out again");
  quad(r, 2, blue);
  f = frame();
  require(f.count("static surfaces with another mesh") + f.count("static surfaces with another material") == 41,
          "Why they were made again");
  r.destroyRetained(&handles[3], 1);
  f = frame();
  require(f.count("static instances removed") == 1 && f.count("static surfaces copied by that") == 40, "One gone");
  for (const auto &zone : f.times->zones)
    if (zone.parent != perf::ZoneTimes::none)
      require(zone.ticks <= f.times->zones[zone.parent].ticks, "A part is no longer than the one around it");
}

// "cost [instances] [added]": what a crash asks of the processor here, the
// meshes' own work (stand-ins in this test) left out.
void cost(int count, int added) {
  perf::recordZones();
  NativeResources r;
  camera(r);
  const auto red = material(r, 1, 1, 0, 0);
  std::vector<remixapi_MeshHandle> meshes;
  for (int i = 0; i < 2000; ++i)
    meshes.push_back(quad(r, 100 + i, red));
  for (int i = 0; i < count; ++i)
    r.createRetained(placed(meshes[i % 1000], float(i)));
  r.setPersistentStatic(true);
  Pipeline p;
  p.persistent = true;
  p.digest = false;
  const auto frame = [&] {
    perf::takeZones();
    r.drawRetained(nullptr);
    p.prepare(r);
    p.commit();
    r.finishFrame();
    return Recorded();
  };
  for (int i = 0; i < 5; ++i)
    frame();
  const auto print = [](const char *name, const Recorded &f) {
    std::printf("%s: sorting all %.2f, which changed %.2f, changed surfaces %.2f, whole list again %.2f (light reuse "
                "signature %.2f), changed "
                "members %.2f ms | written %llu, copied by the layout %llu\n",
                name, f.milliseconds("static list: sorting all of it"), f.milliseconds("which static ones changed"),
                f.milliseconds("writing the changed static surfaces"),
                f.milliseconds("laying out the whole static list again"),
                f.milliseconds("light reuse signature of every surface"),
                f.milliseconds("static list: changed members"), (unsigned long long)f.count("static surfaces written"),
                (unsigned long long)f.count("static surfaces copied by that"));
  };
  print("unchanged", frame());
  // (The first few layouts also touch new memory.)
  for (int i = 0; i < 6; ++i) {
    r.createRetained(placed(meshes[0], float(-1 - i)));
    print("one more", frame());
    frame();
  }
  for (int i = 0; i < added; ++i)
    r.createRetained(placed(meshes[1000 + i % 1000], float(count + i)));
  print("many more", frame());
}

int main(int argc, char **argv) {
  if (argc > 1 && !std::strcmp(argv[1], "cost")) {
    cost(argc > 2 ? std::atoi(argv[2]) : 15000, argc > 3 ? std::atoi(argv[3]) : 1066);
    return 0;
  }
  recorded();
  callerIdentities();
  shellTables();
  normalAnimation();
  textureMotion();
  signatures();
  woundTables();
  membership();
  sequence();
  published();
  std::puts("persistent static set matches the rebuild path");
}
