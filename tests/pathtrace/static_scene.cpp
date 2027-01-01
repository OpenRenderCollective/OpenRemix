// The persistent static set (rtx.native.scene.persistentStatic) against the
// rebuild path: one retained scene, traced every frame by a pipeline that keeps
// the static set's tables and by one that rebuilds everything from the draw
// list, must produce identical trace frames, surface tables, TLAS inputs,
// signatures, descriptors and temporal fields, through updates, visibility
// changes, destroys, mesh and material replacement, dynamic/static
// transitions, history resets and uncommitted frames. CPU only: the mesh
// views are stand-ins with addresses derived from their content.
#include "pathtrace/frame_tables.h"
#include "platform/render_thread.h"
#include "scene/fixtures.h"
#include "scene/static_scene.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <random>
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
    bool fixed = false;               // FrameTables::Inputs::fixedPlaces, as the Vulkan tracer has it
    size_t textureLimit = 4096, sweepPace = trace::places::leastPace;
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
    bool returning = false; // an instance came out of hiding since the last committed frame
    // Whether the static instances' SHARC bytes are the last frame's.
    std::vector<uint8_t> lastStatic;
    uint64_t lastContent = 0;
    bool staticSame = false, modeChanged = false, lastUnits = false, gaveUp = false;
    // What the card has, by frame slot: the prefix's surfaces, brought up to
    // date from the log of changes alone (as Gpu::uploadSurfaces does), and
    // the texture slots, likewise.
    struct Card {
      std::vector<trace::TraceSurface> surfaces;
      uint64_t version = 0;
    } cards[3];
    std::vector<trace::DescriptorRequest> resolved;
    uint64_t resolvedVersion = 0;
    uint64_t copied = 0, looked = 0; // surfaces copied to the card, texture slots resolved, this frame
    void upload() {
      copied = looked = 0;
      const auto *prefix = tables.prefix();
      if (!prefix || !fixed)
        return;
      std::vector<trace::Range> ranges;
      auto &card = cards[serial % 7 == 3 ? 0 : serial % 3]; // (not strictly in turn)
      if (card.surfaces.size() > prefix->surfaces.size() || !tables.changedSurfaces(card.version, 14, ranges))
        ranges = {{0, uint32_t(prefix->surfaces.size())}};
      trace::TraceSurface other; // where the moving surfaces were
      other.vertices = 1;
      card.surfaces.resize(prefix->surfaces.size(), other);
      for (const auto range : ranges) {
        std::copy_n(prefix->surfaces.begin() + range.first, range.count, card.surfaces.begin() + range.first);
        copied += range.count;
      }
      card.version = tables.prefixVersion();
      // (What is in the free entries is nobody's business: nothing refers to them.)
      for (const auto &place : prefix->places)
        require(!std::memcmp(card.surfaces.data() + place.surface, prefix->surfaces.data() + place.surface,
                             place.surfaces * sizeof(trace::TraceSurface)),
                "The card's surfaces are the table's");
      if (!tables.changedRequests(resolvedVersion, ranges))
        ranges = {{0, uint32_t(prefix->requests.size())}};
      resolved.resize(prefix->requests.size());
      for (const auto range : ranges) {
        std::copy_n(prefix->requests.begin() + range.first, range.count, resolved.begin() + range.first);
        looked += range.count;
      }
      resolvedVersion = tables.prefixVersion();
      require(resolved == prefix->requests, "The card's textures are the table's");
    }

    void prepare(NativeResources &resources) {
      frame = scene::prepareSceneFrame(resources, persistent ? &statics : nullptr, opacity, &workers, false, 0.25,
                                       filterEmission, emission);
      emitters = scene::mergedEmitters(frame, persistent ? &statics : nullptr, filterEmission);
      // The traced instances before the tables consume them.
      traced.clear();
      std::vector<std::vector<scene::TraceFrame::Surface>> instances;
      if (frame.staticUnits)
        for (const uint32_t slot : statics.order())
          if (!statics.units()[slot].singular && !statics.hidden(slot))
            instances.push_back(statics.units()[slot].surfaces);
      for (const auto instance : frame.instances)
        instances.emplace_back(instance.begin(), instance.end());
      std::stable_sort(instances.begin(), instances.end(), [](const auto &a, const auto &b) {
        return std::tie(a[0].draw.classification, a[0].draw.instanceId, a[0].draw.instanceIndex) <
               std::tie(b[0].draw.classification, b[0].draw.instanceId, b[0].draw.instanceIndex);
      });
      for (const auto &instance : instances)
        traced.insert(traced.end(), instance.begin(), instance.end());
      if (frame.staticUnits) {
        const auto &order = statics.order();
        std::vector<uint32_t> emitting;
        size_t live = 0;
        for (const auto &unit : statics.units())
          live += unit.live;
        require(live == order.size(), "Every unit is in the order");
        for (size_t i = 0; i < order.size(); ++i) {
          const auto &unit = statics.units()[order[i]];
          require(unit.live, "The order names live units");
          if (i) {
            const auto &before = statics.units()[order[i - 1]];
            require(std::pair(before.id, before.index) < std::pair(unit.id, unit.index), "Units in trace order");
          }
          if (!unit.emitters.empty() && !statics.hidden(order[i]))
            emitting.push_back(order[i]);
        }
        require(emitting == statics.emitting(), "The units with emitters, in trace order");
      }
      for (const uint32_t slot : statics.toggled())
        returning |= !statics.hidden(slot);
      history.begin(epoch, 7, 64, 64);
      pending.clear();
      history.setFallback(&statics);
      trace::FrameTables<FakeEnv>::Inputs in{frame,   &statics, history, previous, pending,
                                             workers, ++serial, reuse,   digest,   textureLimit};
      in.fixedPlaces = fixed;
      in.sweepPace = sweepPace;
      tables.build(env, in);
      validation = tables.validate(env, in);
      signature = {};
      tables.signature(signature);
      changed = !signature.equal(last);
      last = signature;
      modeChanged = std::exchange(lastUnits, frame.staticUnits) != frame.staticUnits;
      modeChanged |= std::exchange(gaveUp, false);
      if (fixed) {
        staticSame = std::exchange(lastContent, tables.staticContent()) == tables.staticContent();
        upload();
      } else {
        staticSame = lastStatic == tables.staticBytes();
        lastStatic = tables.staticBytes();
      }
    }
    void commit() {
      history.commit();
      returning = false;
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

  // An instance out of hiding has the past of one that stood there, where the
  // rebuild path has none for its first frame. In the frame of a history reset
  // that goes for all that stand still (no shader looks at it then).
  bool samePast(const Pipeline &a, trace::TraceSurface &x, const trace::TraceSurface &y) {
    if (x.previousVertices == y.previousVertices || y.previousVertices)
      return true;
    if (!(a.returning || a.history.reset()) || x.previousVertices != x.vertices || x.previousModel != x.model) {
      std::fprintf(stderr, "returning %d, vertices %d, at %g %g, from %g %g\n", a.returning,
                   x.previousVertices == x.vertices, x.model[12], x.model[13], x.previousModel[12],
                   x.previousModel[13]);
      return false;
    }
    x.previousVertices = y.previousVertices;
    x.previousModel = y.previousModel;
    return true;
  }
  std::vector<trace::InstanceInput> shownInputs(std::vector<trace::InstanceInput> inputs) {
    std::erase_if(inputs, [](const auto &input) { return input.hidden; });
    return inputs;
  }

  // a's tables have fixed places, b's are without gaps: the same surfaces,
  // draws and instances in the same order, every number that names a surface
  // or a texture slot naming the same one.
  template <class Check> void compareFixed(const Pipeline &a, const Pipeline &b, Check &&check) {
    const auto &p = a.tables, &q = b.tables;
    const auto optics = p.sheetMaterials(), otherOptics = q.sheetMaterials();
    std::vector<uint32_t> number(p.surfaceCount(), ~0u); // of a's entries among b's
    uint32_t next = 0;
    if (const auto *prefix = p.prefix())
      for (const auto &place : prefix->places)
        for (uint32_t s = 0; s < place.surfaces; ++s)
          number[place.surface + s] = place.hidden ? ~1u : next++;
    const size_t first = p.prefixSurfaces();
    for (size_t i = first; i < p.surfaceCount(); ++i)
      number[i] = next++;
    check(next == q.surfaceCount() && next == p.tracedSurfaces(), "surface count");
    const auto same = [&](uint32_t x, uint32_t y) { // texture slots
      return x < p.requestCount() && y < q.requestCount() && p.request(x).kind == q.request(y).kind &&
             p.request(x).material && p.request(x).material->filter == q.request(y).material->filter &&
             p.request(x).material->wrapU == q.request(y).material->wrapU &&
             p.request(x).material->wrapV == q.request(y).material->wrapV &&
             (p.request(x).kind == trace::DescriptorRequest::Map
                  ? p.request(x).texture->get() == q.request(y).texture->get()
                  : p.request(x).material == q.request(y).material);
    };
    for (size_t i = 0; i < p.surfaceCount(); ++i) {
      auto x = p.surface(i);
      if (number[i] == ~0u) {
        const trace::TraceSurface empty{};
        check(!std::memcmp(&x, &empty, sizeof(x)), "a free entry is empty");
        continue;
      }
      if (number[i] == ~1u)
        continue; // Hidden: the validation has looked at it.
      const auto &y = q.surface(number[i]);
      check(samePast(a, x, y), "last positions");
      check(same(x.textureState[0], y.textureState[0]), "albedo slot");
      if (x.material[0] & trace::measuredSheetMaterialFlag)
        check(optics.at(x.textureState[0]) == otherOptics.at(y.textureState[0]), "optics by slot");
      x.textureState[0] = y.textureState[0];
      const auto optional = [&](uint32_t &m, uint32_t n) {
        check(!m == !n && (!m || same(m - 1, n - 1)), "map slot");
        m = n;
      };
      optional(x.textureState[2], y.textureState[2]);
      for (unsigned map = 0; map < 3; ++map)
        optional(x.pbrTextures[map], y.pbrTextures[map]);
      uint32_t relief = x.relief[0] & 0xffff;
      optional(relief, y.relief[0] & 0xffff);
      x.relief[0] = (x.relief[0] & ~0xffffu) | relief;
      check(!std::memcmp(&x, &y, sizeof(x)), "surface table entry");
    }
    check(p.primaryCount() == q.primaryCount(), "primary draw count");
    for (size_t i = 0; i < p.primaryCount(); ++i) {
      const auto &x = p.primary(i), &y = q.primary(i);
      check(x.model == y.model && number.at(x.surfaceIndex) == y.surfaceIndex && x.count == y.count &&
                x.blended == y.blended && x.solid == y.solid,
            "primary draw");
    }
    const auto inputs = [&](std::vector<trace::InstanceInput> x, const std::vector<trace::InstanceInput> &y,
                            const char *what) {
      for (auto &input : x)
        input.customIndex = number.at(input.customIndex);
      check(x == y, what);
    };
    inputs(shownInputs(p.staticInputs()), q.staticInputs(), "static TLAS inputs");
    inputs(p.dynamicInputs(), q.dynamicInputs(), "dynamic TLAS inputs");
    check(p.dynamicBytes() == q.dynamicBytes(), "SHARC dynamic geometry");
    check(a.staticSame == b.staticSame, "SHARC static geometry change");
    check(p.flags() == q.flags(), "surface flags");
    check(p.reuseSignature() == q.reuseSignature(), "PBR reuse signature");
    check(p.instanceCount() == q.instanceCount(), "instance count");
    // (Going from the set to the draw list or back counts as a change, as does
    // a layout after a frame that was given up.)
    check(a.changed == b.changed || (a.changed && a.modeChanged), "scene change detection");
    check(a.validation.empty(), a.validation.c_str());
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
    if (a.fixed)
      return compareFixed(a, b, check);
    const auto &p = a.tables, &q = b.tables;
    const auto optics = p.sheetMaterials();
    check(optics == q.sheetMaterials(), "descriptor-indexed sheet optics");
    check(p.surfaceCount() == q.surfaceCount(), "surface table size");
    for (size_t i = 0; i < p.surfaceCount(); ++i) {
      auto x = p.surface(i);
      check(samePast(a, x, q.surface(i)), "last positions");
      check(!std::memcmp(&x, &q.surface(i), sizeof(trace::TraceSurface)), "surface table entry");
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

  void sequence(bool fixed) {
    NativeResources resources, legacy;
    Scene scene, legacyScene;
    camera(resources);
    camera(legacy);
    scene.create(resources);
    legacyScene.create(legacy);
    resources.setPersistentStatic(true);
    Pipeline kept, rebuilt;
    kept.persistent = true;
    kept.fixed = fixed;
    kept.digest = rebuilt.digest = !fixed;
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
    require(fixed ? layouts <= 4 : layouts >= 10 && layouts <= 40, "Unexpected number of prefix layouts");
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
  void published(bool fixed) {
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
    kept.fixed = fixed;
    kept.digest = rebuilt.digest = !fixed;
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
void shellTables(bool fixed) {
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
  kept.fixed = fixed;
  kept.digest = rebuilt.digest = !fixed;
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
void callerIdentities(bool fixed) {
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
  kept.fixed = fixed;
  kept.digest = rebuilt.digest = !fixed;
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

// The signature of the local light reuse: what it costs, and that catching up
// with what changed while it was not wanted gives the one it would have been.
void reuseSignature() {
  NativeResources r;
  camera(r);
  const auto mesh = quad(r, 2, material(r, 1, 1, 0, 0));
  for (int i = 0; i < 40; ++i)
    r.createRetained(placed(mesh, float(i)));
  r.setPersistentStatic(true);
  Pipeline p;
  p.persistent = true;
  const auto frame = [&] {
    r.drawRetained(nullptr);
    p.prepare(r);
    p.commit();
    r.finishFrame();
  };
  frame();
  frame();
  require(p.tables.statistics().reuseSurfaces == 0, "An unchanged frame costs nothing");
  r.createRetained(placed(mesh, 50));
  frame();
  require(p.tables.statistics().reuseSurfaces == 1, "The signature costs what changed");
  const uint64_t signature = p.tables.reuseSignature();
  p.reuse = false;
  frame();
  require(p.tables.statistics().reuseSurfaces == 0, "An unwanted signature is not worked out");
  const uint64_t extra = r.createRetained(placed(mesh, 51));
  frame();
  p.reuse = true;
  frame();
  require(p.tables.statistics().reuseSurfaces == 1 && p.tables.reuseSignature() != signature, "One to catch up with");
  r.destroyRetained(&extra, 1);
  frame();
  require(p.tables.statistics().reuseSurfaces == 0 && p.tables.reuseSignature() == signature,
          "The same scene has the same signature");
}

// The places themselves (static_places.h): they rise, do not overlap, keep to
// the table, and only what had to move did; and the log of changes.
void placeRules() {
  std::mt19937 random(5);
  for (int round = 0; round < 60; ++round) {
    std::vector<trace::Place> all;
    for (unsigned i = 0, n = random() % 300; i < n; ++i)
      all.push_back({i, trace::Place::none, 1 + uint32_t(random() % 10 ? random() % 3 : random() % 90)});
    size_t size = trace::places::layOut(all, round % 2);
    trace::places::Sweep sweep;
    for (int step = 0; step < 40; ++step) {
      std::vector<uint32_t> unplaced;
      std::vector<trace::Place> next;
      for (const auto &place : all) {
        for (unsigned added = random() % 25 ? 0 : 1 + random() % 6; added; --added) {
          unplaced.push_back(uint32_t(next.size()));
          next.push_back({0, trace::Place::none, 1 + uint32_t(random()) % (random() % 9 ? 4 : 200)});
        }
        if (random() % 25)
          next.push_back(place);
      }
      const auto before = next;
      std::vector<trace::places::Moved> moved;
      const size_t old = size;
      if (!trace::places::fit(next, unplaced, size, moved)) {
        size = trace::places::layOut(next, true);
        moved.clear();
        sweep = {};
      } else {
        require(size >= old, "The table only grows here");
        size_t used = 0;
        for (const auto &place : next)
          used += place.surfaces;
        trace::places::begin(sweep, size, used, 0xffffff);
        trace::places::advance(sweep, next, size, random() % 100, moved);
        trace::places::settle(moved);
        std::vector<uint8_t> told(next.size(), 0);
        for (const auto &move : moved) {
          require(!told[move.index]++, "Told once of each");
          require(before[move.index].surface == move.before, "Where it was");
        }
        for (size_t i = 0; i < next.size(); ++i)
          require(told[i] || next[i].surface == before[i].surface, "All that moved are told of");
      }
      uint32_t end = 0;
      for (const auto &place : next) {
        require(place.surface != trace::Place::none && place.surface >= end, "Places rise without overlaps");
        end = place.end();
      }
      require(end <= size, "Places keep to the table");
      all = std::move(next);
    }
    // Left alone, a sweep ends, with the free entries spread evenly.
    std::vector<trace::places::Moved> moved;
    size_t used = 0, steps = 0;
    for (const auto &place : all)
      used += place.surfaces;
    for (trace::places::begin(sweep, size, used, 0xffffff); sweep.way != trace::places::Sweep::Way::none; ++steps) {
      require(steps < 20000, "A sweep ends");
      trace::places::advance(sweep, all, size, 50, moved);
      trace::places::begin(sweep, size, used, 0xffffff); // (one that things came in during)
    }
    size_t end = 0;
    for (const auto &place : all) {
      require(place.surface >= end, "Places rise after a sweep");
      end = place.end();
    }
    require(end <= size && size - used >= trace::places::room(used) / 2 &&
                size <= 2 * (used + trace::places::room(used)) + 1024,
            "A table after a sweep has room, and not too much");
    all.resize(all.size() / 8);
  }
  // A new stretch of a world: half a list more within ten frames, anywhere in
  // it, and gone again. No frame lays out all.
  for (const unsigned widest : {3u, 40u}) {
    std::vector<trace::Place> all;
    size_t used = 0;
    const auto grow = [&](size_t surfaces, std::vector<uint32_t> &unplaced) {
      std::vector<trace::Place> added;
      for (size_t n = 0; n < surfaces;) {
        added.push_back({1, trace::Place::none, 1 + uint32_t(random() % widest)});
        n += added.back().surfaces;
      }
      used = 0;
      std::vector<trace::Place> next;
      std::vector<size_t> where;
      for (size_t i = 0; i < added.size(); ++i)
        where.push_back(random() % (all.size() + 1));
      std::sort(where.begin(), where.end());
      for (size_t i = 0, n = 0; i <= all.size(); ++i) {
        for (; n < where.size() && where[n] == i; ++n) {
          unplaced.push_back(uint32_t(next.size()));
          next.push_back(added[n]);
        }
        if (i < all.size())
          next.push_back(all[i]);
      }
      for (const auto &place : next)
        used += place.surfaces;
      all = std::move(next);
    };
    std::vector<uint32_t> unplaced;
    grow(12000, unplaced);
    size_t size = trace::places::layOut(all, true), most = 0;
    trace::places::Sweep sweep;
    for (int step = 0; step < 60; ++step) {
      std::vector<trace::places::Moved> moved;
      unplaced.clear();
      if (step < 10)
        grow(1700, unplaced);
      const size_t foreseen = trace::places::ahead(size);
      require(trace::places::fit(all, unplaced, size, moved), "There is room for a new stretch of a world");
      trace::places::begin(sweep, size, used, 0xffffff);
      require(size <= foreseen, "The next size of the table is known before it");
      trace::places::advance(sweep, all, size, trace::places::pace(step < 10 ? 1700 : 0), moved);
      trace::places::settle(moved);
      size_t surfaces = 0;
      for (const auto &move : moved)
        surfaces += all[move.index].surfaces;
      most = std::max(most, surfaces);
    }
    require(sweep.way == trace::places::Sweep::Way::none, "The sweep ended");
    std::printf("a new stretch: at most %zu of %zu surfaces written in one frame, places in all %zu\n", most, used,
                size);
    all.resize(all.size() / 4);
    used = 0;
    for (const auto &place : all)
      used += place.surfaces;
    std::vector<trace::places::Moved> moved;
    for (int step = 0; step < 40; ++step) {
      trace::places::begin(sweep, size, used, 0xffffff);
      trace::places::advance(sweep, all, size, 2048, moved);
    }
    require(size < 2 * (used + trace::places::room(used)) + 1024,
            "A table that lost most of its surfaces gets shorter");
  }
  trace::ChangeLog log;
  std::vector<uint32_t> table(5000, 0), copies[3] = {table, table, table};
  uint64_t version = 1, held[3] = {1, 1, 1};
  log.restart(1);
  unsigned whole = 0, partial = 0;
  for (int step = 1; step < 4000; ++step) {
    ++version;
    if (step % 1500 == 0) {
      std::fill(table.begin(), table.end(), uint32_t(step));
      log.restart(version);
    } else
      for (unsigned i = 0, n = random() % 40; i < n; ++i) {
        const uint32_t first = random() % 4900, count = random() % 100;
        std::fill_n(table.begin() + first, count, uint32_t(step));
        log.add(version, first, count);
      }
    const unsigned slot = step % 97 ? step % 2 : 2; // (one looks seldom)
    std::vector<trace::Range> ranges;
    if (log.since(held[slot], random() % 20, ranges)) {
      ++partial;
      uint32_t end = 0;
      for (const auto range : ranges) {
        require(range.first >= end, "Ranges ascend");
        end = range.first + range.count;
        std::copy_n(table.begin() + range.first, range.count, copies[slot].begin() + range.first);
      }
    } else {
      ++whole;
      copies[slot] = table;
    }
    held[slot] = version;
    require(copies[slot] == table, "The log names every change");
  }
  require(whole >= 3 && partial > 3000, "Log coverage");
}

// Things come, go, move, and change material, mesh, structure and shell data
// at random, for many frames: the list with fixed places always holds what a
// rebuild writes (compareFixed, validateFixed), and so do the copies on the
// card that follow the log.
void churn(unsigned seed, int frames, size_t textureLimit) {
  std::mt19937 random(seed);
  NativeResources r;
  camera(r);
  const uint8_t white[] = {255, 255, 255, 255}, halves[] = {255, 255, 255, 255, 255, 255, 255, 0};
  texture(r, 0xa, white, 1);
  texture(r, 0xb, halves, 2);
  const auto makeMaterial = [&](uint64_t i) {
    const auto map = random() % 2 ? "0xa" : "0xb";
    switch (random() % 4) {
    case 0:
      return pbr(r, 100 + i, map, float(random() % 100) / 100);
    case 1:
      return emissive(r, 100 + i);
    case 2:
      return material(r, 100 + i, 1, 1, 1, 1, std::filesystem::path("0xb").c_str(), 4);
    default:
      return material(r, 100 + i, float(random() % 100) / 100, 0, 1);
    }
  };
  std::vector<remixapi_MaterialHandle> materials;
  for (int i = 0; i < 24; ++i)
    materials.push_back(makeMaterial(i));
  const auto any = [&](const auto &list) { return list[random() % list.size()]; };
  const auto makeMesh = [&](uint64_t i) {
    switch (random() % 3) {
    case 0:
      return quad(r, 1000 + i, any(materials));
    case 1:
      return cutout(r, 1000 + i, any(materials));
    default:
      return twoSurfaces(r, 1000 + i, any(materials), any(materials));
    }
  };
  std::vector<remixapi_MeshHandle> meshes;
  for (int i = 0; i < 40; ++i)
    meshes.push_back(makeMesh(i));
  const auto somewhere = [&] {
    auto info = placed(any(meshes), float(random() % 1000), float(random() % 1000));
    info.doubleSided = random() % 4 == 0;
    return info;
  };
  std::vector<uint64_t> handles;
  for (int i = 0; i < 300; ++i)
    handles.push_back(r.createRetained(somewhere()));
  r.setPersistentStatic(true);
  Pipeline kept, rebuilt;
  kept.persistent = kept.fixed = true;
  kept.digest = rebuilt.digest = false;
  kept.textureLimit = textureLimit;
  kept.sweepPace = 60;
  uint64_t tailKept = 0, tailAnew = 0;
  uint64_t roomy = 0, layouts = 0, opening = 0, closing = 0, moved = 0, changes = 0, written = 0, unitFrames = 0,
           thrown = 0;
  for (int frame = 0; frame < frames; ++frame) {
    // Quiet, a few, or a crowd.
    unsigned count = random() % 4 == 0 ? 0 : random() % 12;
    if (random() % 40 == 0)
      count = 150;
    const bool growing = frame / 60 % 2 == 0;
    for (; count; --count) {
      const size_t which = handles.empty() ? 0 : random() % handles.size();
      switch (random() % 12) {
      case 0:
      case 1:
      case 2:
        if (growing || handles.empty()) {
          handles.push_back(r.createRetained(somewhere()));
          break;
        }
        [[fallthrough]];
      case 3:
      case 4:
        if (!handles.empty()) {
          r.destroyRetained(&handles[which], 1);
          handles.erase(handles.begin() + which);
        }
        break;
      case 5:
      case 6:
        if (!handles.empty()) {
          const auto u = moveTo(handles[which], float(random() % 1000));
          r.updateRetained(&u, 1);
        }
        break;
      case 7:
      case 8:
        if (!handles.empty()) {
          const auto u = show(handles[which], random() % 2);
          r.updateRetained(&u, 1);
        }
        break;
      case 9:
        if (!handles.empty())
          r.updateRetained(handles[which], somewhere()); // Another mesh: more surfaces, or fewer.
        break;
      case 10:
        if (random() % 3 == 0) {
          const size_t i = random() % materials.size();
          materials[i] = makeMaterial(i);
        }
        break;
      default:
        if (random() % 3 == 0) {
          const size_t i = random() % meshes.size();
          meshes[i] = makeMesh(i);
        }
        break;
      }
    }
    // A new stretch of a world within a few frames, and a cut away from it.
    if (frame % 100 >= 40 && frame % 100 < 50)
      for (int i = 0; i < 160; ++i)
        handles.push_back(r.createRetained(somewhere()));
    if (frame % 100 == 85) {
      std::shuffle(handles.begin(), handles.end(), random);
      const size_t left = std::min<size_t>(handles.size(), 150);
      r.destroyRetained(handles.data() + left, uint32_t(handles.size() - left));
      handles.resize(left);
    }
    // The camera cuts between two places: many hide, others show.
    if (random() % 12 == 0) {
      std::vector<remixapi_SceneInstanceChangeEXT> cut;
      const size_t from = handles.empty() ? 0 : random() % handles.size();
      for (size_t i = 0; i < handles.size(); ++i)
        cut.push_back(show(handles[i], (i + from) % handles.size() < handles.size() * 2 / 3));
      r.updateRetained(cut.data(), uint32_t(cut.size()));
    }
    if (random() % 6 == 0 && !handles.empty())
      if (const auto *entry = r.retained(any(handles)); entry && entry->mesh) {
        const auto *mesh = entry->mesh.get();
        kept.compact(mesh);
        rebuilt.compact(mesh);
      }
    if (random() % 50 == 0)
      r.setPersistentStatic(false);
    if (random() % 25 == 0)
      kept.epoch.reset = rebuilt.epoch.reset = 1 + frame;
    r.drawRetained(nullptr);
    r.setPersistentStatic(true);
    for (unsigned i = 0, n = random() % 5; i < n; ++i)
      r.drawInstance(placed(any(meshes), -float(random() % 100)));
    bool prepared = false;
    if (random() % 30 == 0) {
      // A frame given up halfway (no texture slots left): the next is whole.
      const size_t limit = std::exchange(kept.textureLimit, 3);
      try {
        kept.prepare(r);
        prepared = true; // (Nothing new asked for a slot.)
      } catch (const std::runtime_error &) {
        ++thrown;
        kept.gaveUp = true;
      }
      kept.textureLimit = limit;
    }
    if (!prepared)
      kept.prepare(r);
    r.expandStatic();
    rebuilt.prepare(r);
    compare(kept, rebuilt, 10000 + frame);
    const auto &s = kept.tables.statistics();
    if (kept.frame.staticUnits) {
      ++unitFrames;
      const auto &surfaces = kept.tables.prefix()->surfaces;
      roomy += surfaces.capacity() >= trace::places::ahead(surfaces.size());
      const auto way = kept.tables.prefix()->sweep.way;
      opening += way == trace::places::Sweep::Way::open;
      closing += way == trace::places::Sweep::Way::close;
      if (s.dynamicSurfaces && !s.tailMaterials)
        ++tailKept; // every material of the moving ones where it was
      else
        tailAnew += s.dynamicSurfaces != 0;
      layouts += s.relayouts;
      moved += s.movedSurfaces;
      written += s.prefixWrites;
      changes += s.rebuiltUnits;
    }
    if (random() % 15) { // (Some frames are not committed.)
      kept.commit();
      rebuilt.commit();
    }
    r.finishFrame();
  }
  std::printf("random %u: %llu frames from the set, %llu units built, %llu surfaces written, %llu moved, %llu whole "
              "layouts, %llu frames making room, %llu taking it back\n",
              seed, (unsigned long long)unitFrames, (unsigned long long)changes, (unsigned long long)written,
              (unsigned long long)moved, (unsigned long long)layouts, (unsigned long long)opening,
              (unsigned long long)closing);
  std::printf("  moving ones: materials all as in the last frame in %llu frames, some anew in %llu\n",
              (unsigned long long)tailKept, (unsigned long long)tailAnew);
  require(tailKept && tailAnew, "Random coverage of the moving ones' materials");
  require(roomy * 2 > unitFrames, "The memory for the next step is there before it");
  require(opening && closing && unitFrames > uint64_t(frames) * 8 / 10 && moved && thrown && layouts * 6 < unitFrames,
          "Random coverage");
}

// Two parts of a track the camera cuts between. What is hidden keeps its place:
// a cut writes, moves and copies no surface, whatever else goes on.
void cuts(unsigned seed, bool replica) {
  std::mt19937 random(seed);
  NativeResources r, published;
  camera(r);
  const uint8_t white[] = {255, 255, 255, 255};
  texture(r, 0xa, white, 1);
  std::vector<remixapi_MaterialHandle> materials;
  for (int i = 0; i < 40; ++i)
    materials.push_back(i % 8 ? material(r, 5000 + i, float(i) / 40, 0, 0) : emissive(r, 5000 + i));
  std::vector<remixapi_MeshHandle> meshes;
  for (int i = 0; i < 60; ++i)
    meshes.push_back(i % 3 ? quad(r, 100 + i, materials[i % 40])
                           : twoSurfaces(r, 100 + i, materials[i % 40], materials[(i + 7) % 40]));
  const auto described = [&](remixapi_InstanceIdentityEXT &identity, uint64_t id, float x) {
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.instanceId = id;
    identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    auto info = placed(meshes[random() % meshes.size()], x);
    info.pNext = &identity;
    return info;
  };
  constexpr int count = 1200;
  std::vector<uint64_t> handles;
  remixapi_InstanceIdentityEXT identity{};
  for (int i = 0; i < count; ++i)
    handles.push_back(r.createRetained(described(identity, 0x10000 + i * 977ull % 65521, float(i))));
  const uint64_t idOfFirst = 0x10000;
  r.setPersistentStatic(true);
  r.setRetainedValidation(true);
  Pipeline kept, rebuilt;
  kept.persistent = kept.fixed = true;
  kept.digest = rebuilt.digest = false;
  int part = 0;
  bool known[2] = {};
  uint64_t cutsMade = 0, claimed = 0, given = 0;
  for (int frame = 0; frame < 260; ++frame) {
    bool plain = true; // nothing but the cut
    const bool cut = frame && frame % 4 == 0;
    if (cut) {
      part = !part;
      if (seed > 2) // The game says that the picture has nothing to do with the last one.
        kept.epoch.reset = rebuilt.epoch.reset = 1 + frame;
      std::vector<remixapi_SceneInstanceChangeEXT> changes;
      for (int i = 0; i < count; ++i)
        if (i % 3 != 2) // (one third is seen from both)
          changes.push_back(show(handles[i], i % 3 == part));
      r.updateRetained(changes.data(), uint32_t(changes.size()));
    }
    if (frame > 60 && random() % 3 == 0) {
      plain = false;
      const int i = int(random() % count);
      switch (random() % 6) {
      case 0: // Changes, hidden or not: elsewhere, another mesh.
      case 1:
        r.updateRetained(handles[i], described(identity, 0x10000 + i * 977ull % 65521, float(random() % 5000)));
        break;
      case 2: // Goes for good; another one of its identity comes.
        r.destroyRetained(&handles[i], 1);
        handles[i] = r.createRetained(described(identity, 0x10000 + i * 977ull % 65521, float(i)));
        if (i % 3 != 2) {
          const auto u = show(handles[i], i % 3 == part);
          r.updateRetained(&u, 1);
        }
        break;
      case 3: { // A second one of the identity of one that may be hidden, for this frame and the next.
        const uint64_t twin = r.createRetained(described(identity, 0x10000 + i * 977ull % 65521, -float(i)));
        if (random() % 2) {
          r.drawRetained(nullptr);
          r.expandStatic();
          r.finishFrame();
        }
        r.destroyRetained(&twin, 1);
        break;
      }
      case 4: { // Its mesh is replaced, or its material.
        const size_t m = random() % meshes.size();
        if (random() % 2)
          meshes[m] = quad(r, 100 + m, materials[random() % 40]);
        else
          materials[m % 40] = material(r, 5000 + m % 40, .5f, .25f, float(random() % 9) / 9);
        break;
      }
      default: { // Too many are kept hidden: some are given up.
        r.setParkedLimits(3600, 300);
        ++given;
        break;
      }
      }
    } else
      r.setParkedLimits(3600, 32768);
    if (frame > 60 && frame % 26 == 25) {
      // The game itself draws something moving under the identity of a scene
      // instance, hidden or not.
      auto moving = identity;
      moving.instanceId = idOfFirst + (frame / 26 % 3) * 977ull % 65521;
      moving.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
      auto info = placed(meshes[5], 7);
      info.pNext = &moving;
      r.drawInstance(info);
      plain = false;
      ++claimed;
    }
    r.drawRetained(nullptr);
    require(!r.retainedStatistics().mismatches, "The replay is that of a walk of all");
    NativeResources *seen = &r;
    if (replica) {
      r.publishFrame(published);
      seen = &published;
    }
    kept.prepare(*seen);
    require(kept.frame.staticUnits, "Drawn from the set");
    seen->expandStatic();
    rebuilt.prepare(*seen);
    compare(kept, rebuilt, 20000 + frame);
    const auto &s = kept.tables.statistics();
    if (cut && plain && frame <= 60 && known[part]) {
      ++cutsMade;
      require(!s.rebuiltUnits && !s.prefixWrites && !s.relayouts && !s.assignedMaterials && !s.shiftedInstances &&
                  !s.temporalSurfaces,
              "A cut back to a known place makes nothing again");
      require(kept.statics.toggled().empty() && kept.tables.prefix()->places.size() == size_t(count),
              "What is hidden keeps its place");
    }
    if (frame > 24 && frame <= 60)
      require(!kept.copied, "Nothing to copy to the card for a cut, nor in the frames after it");
    known[part] = true;
    if (random() % 9) {
      kept.commit();
      rebuilt.commit();
    }
    seen->finishFrame();
    if (seen != &r)
      r.finishFrame();
  }
  std::printf("cuts %u: %llu without a surface written, %llu identities taken, %llu times too many hidden, %llu given "
              "up\n",
              seed, (unsigned long long)cutsMade, (unsigned long long)claimed, (unsigned long long)given,
              (unsigned long long)r.retainedStatistics().parkedDropped);
  require(cutsMade >= 10 && claimed && given && r.retainedStatistics().parkedDropped, "Coverage of the cuts");
}

// "cost [instances] [added]": how much work one more static instance and many
// more ask for, with fixed places and without, counted.
void cost(int count, int added) {
  for (const bool fixed : {false, true}) {
    NativeResources r;
    camera(r);
    std::vector<remixapi_MaterialHandle> materials;
    for (int i = 0; i < 300; ++i)
      materials.push_back(material(r, 5000 + i, float(i) / 300, 0, 0));
    std::vector<remixapi_MeshHandle> meshes;
    for (int i = 0; i < 2000; ++i)
      meshes.push_back(quad(r, 100 + i, materials[i % 300]));
    for (int i = 0; i < count; ++i)
      r.createRetained(placed(meshes[i % 1000], float(i)));
    r.setPersistentStatic(true);
    Pipeline p;
    p.persistent = true;
    p.fixed = fixed;
    p.digest = p.reuse = false;
    const auto frame = [&](const char *name) {
      r.drawRetained(nullptr);
      p.prepare(r);
      p.commit();
      r.finishFrame();
      const auto &s = p.tables.statistics();
      const auto *prefix = p.tables.prefix();
      const bool whole = s.relayouts != 0;
      const uint64_t card = fixed ? p.copied : whole ? prefix->surfaces.size() : 0;
      const uint64_t looked = fixed ? p.looked : whole ? prefix->requests.size() : 0;
      if (name)
        std::printf("%s, %s: whole layouts %llu; surfaces written into the list %llu (of them moved %llu), staged for "
                    "the card %llu (%llu bytes); records moved up %llu; materials given slots %llu; textures looked "
                    "up %llu; SHARC bytes compared %llu\n",
                    fixed ? "fixed places" : "without gaps", name, (unsigned long long)s.relayouts,
                    (unsigned long long)s.prefixWrites, (unsigned long long)s.movedSurfaces, (unsigned long long)card,
                    (unsigned long long)(card * sizeof(trace::TraceSurface)), (unsigned long long)s.shiftedInstances,
                    (unsigned long long)s.assignedMaterials, (unsigned long long)looked,
                    (unsigned long long)(whole && !fixed ? p.tables.staticBytes().size() : 0));
      return std::array{s.relayouts, s.prefixWrites, card, looked};
    };
    for (int i = 0; i < 5; ++i)
      frame(nullptr);
    frame("nothing new");
    uint64_t layouts = 0;
    for (int i = 0; i < 8; ++i) {
      r.createRetained(placed(meshes[i], float(-1 - i)));
      const auto work = frame(i < 3 || i == 7 ? "one more" : nullptr);
      layouts += work[0];
      if (fixed && !work[0])
        require(work[1] <= 4096 + 64 && work[3] == 0, "One more costs a part of the list");
      if (fixed)
        for (int quiet = 0; quiet < 3; ++quiet)
          frame(nullptr); // (each slot of the card catches up)
    }
    for (int i = 0; i < added; ++i)
      r.createRetained(placed(meshes[1000 + i % 1000], float(count + i)));
    frame("many more");
    for (int quiet = 0; quiet < 3; ++quiet)
      frame(nullptr);
    r.createRetained(placed(meshes[9], -20));
    layouts += frame("one more after those")[0];
    if (fixed)
      require(layouts <= 1, "Few whole layouts");
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && !std::strcmp(argv[1], "cost")) {
    cost(argc > 2 ? std::atoi(argv[2]) : 15000, argc > 3 ? std::atoi(argv[3]) : 1066);
    return 0;
  }
  placeRules();
  for (unsigned seed = 1; seed <= 4; ++seed)
    churn(seed, 500, seed == 4 ? 90 : 4096);
  for (unsigned seed = 1; seed <= 6; ++seed)
    cuts(seed, seed % 2);
  cost(3000, 200);
  reuseSignature();
  callerIdentities(false);
  callerIdentities(true);
  shellTables(false);
  shellTables(true);
  normalAnimation();
  textureMotion();
  signatures();
  woundTables();
  membership();
  sequence(false);
  sequence(true);
  published(false);
  published(true);
  std::puts("persistent static set matches the rebuild path");
}
