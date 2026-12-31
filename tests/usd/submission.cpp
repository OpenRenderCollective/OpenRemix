// A mod's replacements made ready off the Present thread, published and drawn.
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
} // namespace

int main() {
  const std::string a = "/RootNode/meshes/mesh_0000000000000001";
  PreparedMeshes meshes;
  std::mutex mutex;
  auto copies = quad(a + "/plants", "default", 1);
  for (int i = 0; i < 1000; ++i) {
    auto &copy = copies.copies.emplace_back();
    copy.id = a + "/plants:instance" + std::to_string(i);
    copy.transform = copies.transform;
    copy.transform[12] = i;
  }
  meshes.add(std::move(copies), mutex);
  meshes.add(quad(a + "/house", "default", 2), mutex);
  require(meshes.parts.size() == 2 && meshes.meshes.size() == 1001, "a mesh's copies hold its geometry once");
  Snapshot snapshot;
  snapshot.scene = {{"materials", Json::array()},
                    {"lights", Json::array()},
                    {"replacements", {{"meshes", {{{"path", a}}}}, {"lights", Json::array()}}}};

  NativeResources resources;
  Submission submission(resources, prepareMod(snapshot, std::move(meshes), {}), 0x4d4f440000100000ull);
  while (!submission.publish(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)))
    ;
  remixapi_InstanceInfo parent{};
  parent.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  for (int i = 0; i < 3; ++i)
    parent.transform.matrix[i][i] = 1;
  submission.draw(false, 1, &parent, a);
  require(resources.draws().size() == 1001, "all of it draws");
  std::set<float> places;
  std::set<const void *> surfaces;
  for (const auto &draw : resources.draws()) {
    places.insert(draw.model[12]);
    surfaces.insert(draw.surface.get());
  }
  require(places.size() == 1000 && surfaces.size() == 2, "each copy at its own place, with the one geometry");
  std::puts("submission passed");
}
