#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <remix/remix_native_ext.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace remix {
  class NativeResources;
}
namespace remix::usd {
  // Mods replace scene instances too (remixapi_AddSceneInstancesEXT). One that
  // names its replacement key (remixapi_InstanceInfoReplacementHashEXT: a
  // host's static props) is kept here as well, as it was described, and offered
  // to the mods as DrawInstance does; the kept instance is hidden while a mod
  // draws in its place. Mods load after the scene and change under it, so an
  // instance a mod names is offered every frame, until its replacement stands
  // still and is held (usd::modInstance): then nothing is asked for it until
  // the host changes it, its mesh is replaced, or the mods let go of it
  // (takeWoken). A description with a structure not copied here stays the
  // runtime's alone, unreplaced.
  class SceneReplacements {
  public:
    // Its handle was made with this description, or got it.
    void describe(NativeResources &resources, uint64_t handle, const remixapi_InstanceInfo &info);
    // ChangeSceneInstances, for all of the host's instances.
    void change(NativeResources &resources, const remixapi_SceneInstanceChangeEXT *changes, uint32_t count);
    void remove(uint64_t handle);
    // Before a replay relative to origin (null: none).
    void offer(NativeResources &resources, const float *origin);
    size_t offered() const { return offered_.size(); }

  private:
    struct Replaceable {
      remixapi_InstanceInfo info{};
      remixapi_InstanceIdentityEXT identity{};
      remixapi_InstanceInfoReplacementHashEXT replacement{};
      remixapi_InstanceReplacementKeysEXT keys{};
      remixapi_InstanceInfoBlendEXT blend{};
      remixapi_InstanceInfoCameraCullingEXT culling{};
      remixapi_InstanceInfoMaterialEXT material{};
      std::array<uint64_t, 8> keyValues{};
      bool hasIdentity = false, hasKeys = false, hasBlend = false, hasCulling = false, hasMaterial = false;
      bool visible = true;   // as the host has it
      bool replaced = false; // a mod draws in its place: the kept instance is hidden
      bool held = false;     // and goes on doing so: it is not in offered_
      bool named() const;
      remixapi_InstanceInfo described();
    };
    static std::unique_ptr<Replaceable> copy(const remixapi_InstanceInfo &info);
    void offer(NativeResources &resources, const float *origin, uint64_t handle, Replaceable &kept);
    std::unordered_map<uint64_t, std::unique_ptr<Replaceable>> instances_;
    // Of those, the ones the host shows, a mod names (as of generation_, a
    // usd::modMeshGeneration()) and nothing holds: only these are offered.
    std::unordered_set<uint64_t> offered_;
    uint64_t generation_ = 0;
    std::vector<uint64_t> disturbed_, woken_, pass_;
  };
} // namespace remix::usd
