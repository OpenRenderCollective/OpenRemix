// A PointInstancer's copies draw as far as the mod says (remix:cullingRadius).
#include "usd/submission.h"
#include <cstdio>
#include <cstdlib>

using namespace remix;
using namespace remix::usd;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
  ComposedMesh triangle(const std::string &id, float x, float reach) {
    ComposedMesh mesh;
    mesh.id = id;
    for (int i = 0; i < 4; ++i)
      mesh.transform[i * 5] = 1;
    mesh.transform[12] = x;
    mesh.drawDistance = reach;
    mesh.alphaState = Json::object();
    ComposedSurface surface;
    surface.material = "default";
    surface.vertices = {0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0, 0, 0, 1, 1, 1};
    mesh.surfaces.push_back(std::move(surface));
    return mesh;
  }
} // namespace

int main() {
  const std::string root = "/RootNode/meshes/mesh_0000000000000001";
  PreparedMeshes meshes;
  std::mutex mutex;
  meshes.add(triangle(root + "/near", 10, 20), mutex);
  meshes.add(triangle(root + "/far", 30, 20), mutex);
  meshes.add(triangle(root + "/always", 1000, 0), mutex);
  Snapshot snapshot;
  snapshot.scene = {{"materials", Json::array()},
                    {"lights", Json::array()},
                    {"replacements", {{"meshes", {{{"path", root}}}}, {"lights", Json::array()}}}};
  NativeResources resources;
  Submission submission(resources, prepareMod(snapshot, std::move(meshes), {}), 0x4d4f440000100000ull);
  while (!submission.publish(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)))
    ;
  // The number drawn with the camera at x, the host's instance at `place`.
  const auto drawn = [&](float x, float place) {
    resources.finishFrame();
    remixapi_CameraInfoParameterizedEXT view{};
    view.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    view.position = {x, 0, 0};
    view.forward = {0, 0, 1};
    view.up = {0, 1, 0};
    view.right = {1, 0, 0};
    view.fovYInDegrees = 60;
    view.aspect = 1;
    view.nearPlane = .1f;
    view.farPlane = 10000;
    remixapi_CameraInfo camera{};
    camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camera.type = REMIXAPI_CAMERA_TYPE_WORLD;
    camera.pNext = &view;
    resources.setupCamera(camera);
    remixapi_InstanceInfo parent{};
    parent.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    for (int i = 0; i < 3; ++i)
      parent.transform.matrix[i][i] = 1;
    parent.transform.matrix[0][3] = place;
    submission.draw(false, 1, &parent, root);
    return resources.draws().size();
  };
  require(drawn(0, 0) == 2, "the copy within its reach, and the one without");
  require(drawn(20, 0) == 3, "both within reach of a camera between them");
  require(drawn(500, 0) == 1, "only the one that always draws");
  require(drawn(500, 480) == 3, "where the host's instance puts them");
  std::puts("draw distance passed");
}
