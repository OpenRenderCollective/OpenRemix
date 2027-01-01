// NativeResources::applyFreeCamera: the world and 3D sky cameras, the lens,
// what stays the host's, view jumps and the hidden view model.
#include "scene/fixtures.h"
#include <cmath>
#include <cstring>

using namespace remix;
using namespace remix::test;
namespace fc = remix::scene::free_camera;

namespace {
  // A column-major look-along-+z camera at a position, turned about y.
  remixapi_CameraInfo camera(remixapi_CameraType type, float x, float y, float z, float yaw = 0) {
    remixapi_CameraInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    info.type = type;
    const float c = std::cos(yaw), s = std::sin(yaw);
    // The rows of the view are the camera's axes: right, up and forward.
    const float view[16] = {c, 0, s, 0, 0, 1, 0, 0, -s, 0, c, 0, -(c * x - s * z), -y, -(s * x + c * z), 1};
    const float projection[16] = {1, 0, 0, 0, 0, 2, 0, 0, .01f, .02f, 1000.f / 999, 1, 0, 0, -1000.f / 999, 0};
    std::memcpy(info.view, view, sizeof(view));
    std::memcpy(info.projection, projection, sizeof(projection));
    return info;
  }
  bool close(const scene::Matrix &a, const scene::Matrix &b, float tolerance = 1e-5f) {
    for (int i = 0; i < 16; ++i)
      if (std::abs(a[i] - b[i]) > tolerance * std::max(1.f, std::abs(b[i])))
        return false;
    return true;
  }
  scene::FreeCameraView viewOf(const scene::Matrix &gameView, double forward = 0) {
    scene::FreeCameraView view;
    view.active = true;
    view.viewToWorld = fc::affineInverse(scene::widen(gameView));
    view.viewToWorld[3] = {view.viewToWorld[3].xyz() + forward * view.viewToWorld[2].xyz(), 1};
    return view;
  }
} // namespace

int main() {
  constexpr uint32_t world = REMIXAPI_CAMERA_TYPE_WORLD, sky = REMIXAPI_CAMERA_TYPE_SKY;
  NativeResources r;
  require(!r.perspectiveCamera(), "No camera yet");
  r.setupCamera(camera(REMIXAPI_CAMERA_TYPE_WORLD, 100000, 50, -30000, .4f));
  r.setupCamera(camera(REMIXAPI_CAMERA_TYPE_SKY, 7, 8, 9, .4f));
  require(r.perspectiveCamera() && r.worldCameraSetups() == 1, "The host's camera is seen");
  const auto gameView = r.view(world), gameCamera = r.camera(world), gameSky = r.view(sky);
  const auto gameProjection = r.projection(world);
  const auto depth = r.reverseDepth(world);

  // At the game's camera the picture is the game's.
  r.applyFreeCamera(viewOf(gameView));
  require(close(r.view(world), gameView) && close(r.camera(world), gameCamera) && r.projection(world) == gameProjection,
          "The free camera starts at the game's view");
  require(close(r.view(sky), gameSky), "The 3D sky starts at the game's");
  for (int i = 0; i < 4; ++i)
    require(std::abs(r.reverseDepth(world)[i] - depth[i]) <= 1e-4f * std::max(1.f, std::abs(depth[i])), "Depth");
  require(r.temporalEpoch() == scene::TemporalEpoch{}, "Starting keeps the histories");

  // Moved, turned and zoomed, two frames running: nothing adds up.
  auto moved = viewOf(gameView, 25);
  fc::CameraPose pose;
  const auto convention = fc::readConvention(moved.viewToWorld, true);
  pose = fc::poseFromViewToWorld(moved.viewToWorld, convention);
  fc::turnLevel(pose, .5, .1, 0, {0, 1, 0}, convention);
  moved.viewToWorld = fc::viewToWorldFromPose(pose, convention);
  moved.projectionScale = 2;
  r.applyFreeCamera(moved);
  r.applyFreeCamera(moved);
  require(r.projection(world)[0] == 2 * gameProjection[0] && r.projection(world)[5] == 2 * gameProjection[5] &&
              r.projection(world)[8] == gameProjection[8] && r.projection(world)[9] == gameProjection[9] &&
              r.projection(world)[10] == gameProjection[10] && r.projection(world)[14] == gameProjection[14],
          "The lens changes the field of view alone, once");
  require(r.authoredView(world) == gameView && r.authoredProjection(world) == gameProjection,
          "The host's own camera is kept");
  // The 3D sky turns with the world and stays at its place.
  const auto skyToWorld = fc::affineInverse(scene::widen(r.view(sky)));
  require(std::abs(skyToWorld[3].x - 7) < 1e-3 && std::abs(skyToWorld[3].y - 8) < 1e-3 &&
              std::abs(skyToWorld[3].z - 9) < 1e-3,
          "The 3D sky's place is its own");
  require(dot(skyToWorld[2].xyz(), moved.viewToWorld[2].xyz()) > 1 - 1e-6, "The 3D sky looks the same way");

  // A jump restarts the temporal effects and keeps what is stored in the world.
  moved.cut = true;
  r.applyFreeCamera(moved);
  require(r.temporalEpoch().reset == 1 && r.hostEpoch() == scene::TemporalEpoch{}, "A jump is a cut");
  moved.cut = false;

  // The view model is left out while asked, and published frames know it all.
  const auto mesh = quad(r, 2, material(r, 1, 1, 1, 1));
  auto gun = instance(mesh);
  r.setupCamera(camera(REMIXAPI_CAMERA_TYPE_VIEW_MODEL, 0, 0, 0));
  gun.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL;
  r.drawInstance(gun);
  r.drawInstance(instance(mesh, 5));
  moved.hideViewModel = true;
  r.applyFreeCamera(moved);
  NativeResources frame;
  r.publishFrame(frame);
  require(frame.temporalEpoch() == r.temporalEpoch() && frame.view(world) == r.view(world), "Published");
  require(!frame.applyViewModel(1), "A hidden view model is not traced");
  size_t hidden = 0;
  for (const auto &draw : frame.draws())
    hidden += !draw.rasterVisible;
  require(hidden == 1, "Only the view model is hidden");

  // Off: the host's own again.
  r.applyFreeCamera({});
  require(r.view(world) == gameView && r.camera(world) == gameCamera && r.projection(world) == gameProjection &&
              r.view(sky) == gameSky,
          "Stopping gives the host's camera back");
  std::puts("Free camera scene test passed");
}
