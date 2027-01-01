// A mod's replacements made ready off the Present thread, published, drawn, and
// taken apart after a swap.
#include "usd/submission.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace remix;
using namespace remix::usd;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
  using Clock = std::chrono::steady_clock;
  ComposedMesh quad(const std::string &id, const std::string &material, float size) {
    ComposedMesh mesh;
    mesh.id = id;
    for (int i = 0; i < 4; ++i)
      mesh.transform[i * 5] = 1;
    mesh.alphaState = Json::object();
    ComposedSurface surface;
    surface.material = material;
    const float corners[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
    for (const auto &corner : corners)
      for (const float value : {corner[0] * size, corner[1] * size, 0.f, 0.f, 0.f, 1.f, corner[0], corner[1]})
        surface.vertices.push_back(value);
    mesh.surfaces.push_back(std::move(surface));
    return mesh;
  }
  template <class F> int calls(F &&step) {
    for (int n = 1; n < 100000; ++n)
      if (step())
        return n;
    require(false, "it ends");
    return 0;
  }

  // New geometry comes a part a frame, the nearest first, what is behind the
  // camera as if twice as far away; each replacement whole, or not yet.
  void budget() {
    const float at[] = {40, 10, -25, 30, 20, 60};
    const std::vector<int> expected = {1, 4, 3, 0, 2, 5};
    const auto name = [](size_t n) { return "/RootNode/meshes/mesh_000000000000010" + std::to_string(n); };
    PreparedMeshes meshes;
    std::mutex mutex;
    for (size_t n = 0; n < std::size(at); ++n) {
      auto mesh = quad(name(n) + "/piece", "default", float(n + 1));
      // About 4 MB on the graphics card, each corner another vertex.
      auto &vertices = mesh.surfaces[0].vertices;
      const auto one = vertices;
      for (int copy = 1; copy < 9000; ++copy)
        for (size_t v = 0; v < one.size(); ++v)
          vertices.push_back(one[v] + (v % 8 == 2 ? float(copy) : 0.f));
      meshes.add(std::move(mesh), mutex);
    }
    Json roots = Json::array();
    for (size_t n = 0; n < std::size(at); ++n)
      roots.push_back({{"path", name(n)}});
    Snapshot snapshot;
    snapshot.scene = {{"materials", Json::array()},
                      {"lights", Json::array()},
                      {"replacements", {{"meshes", roots}, {"lights", Json::array()}}}};
    NativeResources resources;
    Submission submission(resources, prepareMod(snapshot, std::move(meshes), {}), 0x4d4f440000200000ull);
    submission.publish(Clock::now() + std::chrono::hours(1));
    resources.setKeepStillMods(true);
    remixapi_CameraInfo camera{REMIXAPI_STRUCT_TYPE_CAMERA_INFO};
    for (int i = 0; i < 3; ++i)
      camera.view[i][i] = camera.projection[i][i] = 1;
    camera.view[3][3] = camera.projection[2][3] = 1; // it looks along +z
    camera.projection[3][2] = -.1f;
    resources.setupCamera(camera);
    std::vector<int> order;
    uint64_t largest = 0;
    int frames = 0;
    for (; order.size() < std::size(at); ++frames) {
      require(frames < 60, "nothing waits for ever");
      resources.finishFrame();
      submission.settleKept();
      uint64_t bytes = 0;
      std::vector<std::pair<float, int>> now;
      for (int n = 0; n < int(std::size(at)); ++n) {
        remixapi_Transform transform{};
        for (int i = 0; i < 3; ++i)
          transform.matrix[i][i] = 1;
        transform.matrix[2][3] = at[n];
        const bool before = std::find(order.begin(), order.end(), n) != order.end();
        const bool ready = submission.affordable(name(n), transform);
        require(ready || !before, "what is there stays");
        if (ready && !before) {
          now.push_back({at[n] < 0 ? -2 * at[n] : at[n], n});
          bytes += resources.meshGpuBytes(submission.instances()[n].mesh);
        }
      }
      // (All of the first frame is new: in the host's order.)
      if (frames)
        std::sort(now.begin(), now.end());
      for (const auto &[distance, n] : now)
        order.push_back(n);
      largest = std::max(largest, bytes);
    }
    require(largest <= 8u << 20 && frames >= 3, "no frame brings more than its part");
    // The first two were taken before anything was known to wait.
    std::vector<int> rest;
    for (const int n : expected)
      if (n != order[0] && n != order[1])
        rest.push_back(n);
    require(std::equal(rest.begin(), rest.end(), order.begin() + 2, order.end()), "the nearest first");
  }
} // namespace

int main() {
  budget();
  const std::string a = "/RootNode/meshes/mesh_0000000000000001", b = "/RootNode/meshes/mesh_0000000000000002";
  PreparedMeshes meshes;
  std::mutex mutex;
  // The first replacement: 20000 copies of one mesh. The second: a material
  // that does not exist. The third belongs to no replacement.
  auto copies = quad(a + "/plants", "default", 1);
  copies.alphaState = {{"alphaTestEnabled", true}, {"alphaTestReferenceValue", 77}};
  for (int i = 0; i < 20000; ++i) {
    auto &copy = copies.copies.emplace_back();
    copy.id = a + "/plants/" + std::to_string(i);
    copy.transform = copies.transform;
    copy.transform[12] = i;
  }
  meshes.add(std::move(copies), mutex);
  meshes.add(quad(a + "/house", "default", 2), mutex);
  meshes.add(quad(b + "/thing", "missing", 3), mutex);
  meshes.add(quad(b + "0/other", "default", 4), mutex);
  Snapshot snapshot;
  snapshot.scene = {{"materials", Json::array()},
                    {"lights", Json::array()},
                    {"replacements", {{"meshes", {{{"path", a}}, {{"path", b}}}}, {"lights", Json::array()}}}};
  auto mod = prepareMod(snapshot, std::move(meshes), {});
  require(mod.instances.info.size() == 20002 && mod.parts.size() == 3 && mod.blends.size() == 2,
          "instances of the mod's replacements, equal states once");

  NativeResources resources;
  Submission submission(resources, std::move(mod), 0x4d4f440000100000ull);
  // (A deadline already past still comes to an end where each call does a step.)
  require(calls([&] { return submission.publish(Clock::now() + std::chrono::microseconds(20)); }) >= 1, "published");
  require(submission.ready(a) && !submission.ready(b), "a replacement with a part that failed stays the game's");
  remixapi_InstanceInfo parent{};
  parent.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  for (int i = 0; i < 3; ++i)
    parent.transform.matrix[i][i] = 1;
  submission.draw(false, 1, &parent, a);
  require(resources.draws().size() == 20001, "all of it draws");
  std::set<float> places;
  size_t tested = 0;
  for (const auto &draw : resources.draws()) {
    places.insert(draw.model[12]);
    tested += draw.surface->vertices[2].position[0] == 1;
  }
  require(places.size() == 20000 && tested == 20000, "each copy at its own place, with its own mesh");
  resources.finishFrame();
  submission.draw(false, 1, &parent, b);
  require(resources.draws().empty(), "nothing of the one that failed");

  // Still for a while, it is kept as scene instances, which leave the scene with
  // the first step and are destroyed over the next ones.
  resources.setKeepStillMods(true);
  remixapi_InstanceIdentityEXT identity{};
  identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
  identity.instanceId = 7;
  parent.pNext = &identity;
  // The static set takes them a part a frame; what is left draws as before, so
  // that each frame has every instance once.
  resources.setPersistentStatic(true);
  size_t members = 0, most = 0, steps = 0;
  for (int frame = 0; frame < 40; ++frame) {
    resources.finishFrame();
    submission.draw(false, 1, &parent, a);
    const size_t left = resources.draws().size();
    if (submission.settleKept())
      resources.drawRetained(nullptr);
    const size_t now = resources.retainedStatistics().staticMembers;
    require(now + left == 20001, "in every frame each instance draws once");
    most = std::max(most, now - members);
    steps += now != members;
    members = now;
    resources.expandStatic();
    std::set<uint64_t> ids;
    for (const auto &draw : resources.draws())
      ids.insert(draw.instanceId);
    require(ids.size() == 20001, "each with an identity of its own");
  }
  require(most <= 1000 && steps >= 20, "a part of a large replacement a frame");
  resources.setPersistentStatic(false);
  resources.finishFrame();
  submission.draw(false, 1, &parent, a);
  submission.settleKept();
  resources.drawRetained(nullptr);
  require(submission.keptInstances() == 20001 && resources.retainedCount() == 20001 &&
              resources.draws().size() == 20001,
          "kept as scene instances");
  std::vector<std::shared_ptr<const scene::Mesh>> none;
  submission.dismantle(Clock::now(), none);
  resources.finishFrame();
  resources.drawRetained(nullptr);
  require(resources.draws().empty() && resources.retainedCount() > 0, "out of the scene at once, not all destroyed");

  const auto mesh = resources.findMesh(uint64_t(reinterpret_cast<uintptr_t>(submission.instances()[0].mesh)));
  const std::weak_ptr<const scene::Mesh> held = mesh;
  require(bool(mesh), "its mesh is registered");
  const uint64_t handle = uint64_t(reinterpret_cast<uintptr_t>(submission.instances()[0].mesh));
  std::vector<std::shared_ptr<const scene::Mesh>> gone;
  calls([&] { return submission.dismantle(Clock::now() + std::chrono::microseconds(20), gone); });
  require(gone.size() == 2 && !resources.findMesh(handle), "taken apart, its geometry handed over");
  require(resources.retainedCount() == 0, "no scene instance is left");
  std::puts("submission passed");
}
