// A mod's replacements made ready off the Present thread, published, drawn, and
// taken apart after a swap.
#include "usd/submission.h"
#include <cstdio>
#include <cstdlib>
#include <set>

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
} // namespace

int main() {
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

  const uint64_t handle = uint64_t(reinterpret_cast<uintptr_t>(submission.instances()[0].mesh));
  require(bool(resources.findMesh(handle)), "its mesh is registered");
  std::vector<std::shared_ptr<const scene::Mesh>> gone;
  calls([&] { return submission.dismantle(Clock::now() + std::chrono::microseconds(20), gone); });
  require(gone.size() == 2 && !resources.findMesh(handle), "taken apart, its geometry handed over");
  std::puts("submission passed");
}
