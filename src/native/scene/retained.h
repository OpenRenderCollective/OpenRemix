#pragma once
#include "scene/types.h"
#include <array>
#include <memory>
#include <utility>
#include <vector>

namespace remix::scene {
  // A remixapi_InstanceInfo whose pNext chain has been validated and flattened.
  // Mesh and material override stay handles; resolving them yields Draw records.
  struct InstanceDescription {
    uint64_t mesh = 0, materialOverride = 0;
    Matrix model = identity();
    // remixapi_InstanceInfoTexcoordTransformEXT: scale, offset; velocity.
    std::array<float, 4> texcoord{1, 1, 0, 0};
    std::array<float, 2> texcoordVelocity{};
    // Hidden, ignored and first-person-shadow categories: validated, never drawn.
    bool hidden = false;
    uint32_t categoryFlags = 0;
    bool doubleSided = false;
    Blend blend;
    bool hasAlphaState = false, alphaTest = false;
    uint32_t alphaCompare = 7;
    float alphaReference = 0;
    bool hasRasterState = false, depthTest = true, depthWrite = true, disableColorWrites = false;
    uint32_t depthCompare = 3;
    // Draw defaults (no identity): frame-local, dynamic, raster visible.
    bool hasIdentity = false;
    uint64_t instanceId = 0;
    uint32_t classification = 1;
    bool rasterVisible = true;
    // A caller identity that takes part in the per-frame duplicate check.
    bool traceIdentity = false;
    bool instanced = false;
    // GPU instancing input. Borrowed from the caller: valid only during the call.
    const remixapi_Transform *instanceValues = nullptr;
    uint32_t instanceCount = 0;
    std::shared_ptr<std::vector<Matrix>> bones;
    // remixapi_InstanceInfoHaloEXT: a halo source, kept out of the scene.
    bool halo = false;
    bool wireframe = false; // remixapi_InstanceInfoWireframeEXT
    Halo haloParameters;
    // remixapi_InstanceInfoMaskEXT. maskSource: a coverage source, kept out of
    // the scene (maskParameters). Otherwise maskGroup != 0 marks a masked
    // raster-only overlay.
    bool maskSource = false;
    Mask maskParameters;
    uint8_t maskGroup = 0;
    bool maskOutside = false;
    // Role CUT: a scene instance like any other, with the group whose
    // coverage hides it from the camera.
    uint8_t cutGroup = 0;
    // remixapi_InstanceInfoCameraCullingEXT flags (camera rays only).
    uint8_t cameraCull = 0;
    // remixapi_InstanceInfoCameraOnlyEXT: no ray but the camera's meets it.
    bool cameraOnly = false;
    // remixapi_InstanceInfoEmissiveColorEXT (all zero: none).
    std::array<float, 3> emissiveColor{};
    // remixapi_InstanceInfoTransmittanceColorEXT (all zero: none).
    std::array<float, 3> transmittanceColor{};
    // remixapi_InstanceInfoBackdropEXT role (0: none).
    uint8_t backdrop = 0;
    // remixapi_InstanceInfoRasterOrderEXT (0: sorted by depth).
    uint32_t rasterOrder = 0;
    // remixapi_InstanceInfoSpriteEXT (0: none).
    uint32_t spriteFlags = 0;
    float spriteSoft[3] = {};
    // remixapi_InstanceInfoWoundCutEXT (null: none): its parameters and the
    // cut texture's name, which buildDraws resolves.
    std::shared_ptr<const WoundCut> wound;
  };
  // Throws the codes DrawInstance returns. Mesh-independent checks only.
  void describeInstance(const remixapi_InstanceInfo &info, InstanceDescription &out);

  // A registered draw (remixapi_AddSceneInstancesEXT). The description is kept
  // chain-free; records are ready Draws, rebuilt only when the description, the
  // mesh or a material they were resolved from changes.
  struct RetainedInstance {
    uint64_t handle = 0;
    InstanceDescription description; // instanceValues is always null here
    std::vector<Matrix> locals;      // GPU instancing transforms, object space
    bool visible = true;
    bool callerIdentity = false; // InstanceIdentityEXT given: never reclassified
    bool placed = true;          // every world transform is finite
    bool watch = false;          // resolved without a live mesh or material handle
    bool moving = false;         // demoted to dynamic by a transform change
    uint64_t lastMove = 0;
    // Persistent static set (NativeResources::setPersistentStatic). revision
    // changes whenever the records do. member: drawn through the static set by
    // the last replay, from the records of memberRevision. logged: the handle
    // is in the consumer's change list. parked: no member while the host hides
    // it, but the consumer keeps what it has of it (memberRevision), so that it
    // comes back at no more than the cost of a flag. parkedSince: the replay
    // that parked it.
    uint64_t revision = 0, memberRevision = 0;
    uint64_t resolvedModGeneration = 0;
    bool staticEligible = false, member = false, logged = false, parked = false;
    uint64_t parkedSince = 0;
    uint32_t parkedDraws = 0; // its part of what NativeResources counts
    // What a replay need not look at (NativeResources::drawRetained). settled:
    // a member drawn frame after frame as it is, counted in RestingRetained.
    // awake: in the list of entries the next replay looks at. An entry that is
    // neither draws nothing and stays so. stale: something it was resolved from
    // was replaced or destroyed; it resolves again when next looked at.
    bool settled = false, awake = false, stale = false;
    bool staticEmissive = false; // a traced record has emission (Settings' local-light detection)
    uint64_t resolution = 0;     // which of NativeResources' resolves made the records (RetainedUsers)
    uint32_t surfaceCount = 0;
    uint32_t order = 0; // its slot in the API's table: replays draw in this order (kept in a replica)
    // Visibility culling (NativeResources::setRetainedVisibilityCull): the
    // partition's clusters its world bounds touch, found for these records
    // (clustersRevision) in this partition (clustersPartition). clustersAll:
    // not told apart (no camera culling by visibility asked for, a skinned,
    // sky or view-model draw, too many clusters, none): always drawn.
    uint64_t clustersRevision = ~0ull, clustersPartition = ~0ull;
    bool clustersAll = true;
    // In the entry itself: the replay reads them for every instance.
    static constexpr uint32_t maxClusters = 16;
    uint32_t clusterCount = 0;
    std::array<int32_t, maxClusters> clusters{};
    std::shared_ptr<Mesh> mesh;                       // what the mesh handle resolved to
    std::vector<std::shared_ptr<Material>> resolved;  // what the material handles resolved to
    std::vector<Draw> records;                        // instance-major, surfaceCount per instance
    uint32_t instanceCount() const { return description.instanced ? uint32_t(locals.size()) : 1u; }
  };

  // Statistics of the last DrawRetainedInstances call.
  struct RetainedStatistics {
    uint64_t registered = 0, appended = 0, draws = 0, resolved = 0, overCapacity = 0, moving = 0;
    // Persistent static set: members drawn by this replay and their draws
    // (both included above), and handles whose membership or records changed.
    uint64_t staticMembers = 0, staticDraws = 0, staticChanges = 0;
    // Hidden entries the static set's consumer still keeps, and their draws;
    // those it was told to give up since the start (setParkedLimits).
    uint64_t parked = 0, parkedDraws = 0, parkedDropped = 0;
    // Visibility culling: whether this replay culled (the camera in a
    // cluster), instances left out as unseen from it, and instances that are
    // always drawn (RetainedInstance::clustersAll).
    bool culling = false;
    uint64_t unseen = 0, unrestricted = 0;
    // Entries this replay looked at, and since the start: replays that looked
    // at all of them, replays checked against such a walk
    // (setRetainedValidation) and those of them that were wrong.
    uint64_t visited = 0, wholeWalks = 0, validations = 0, mismatches = 0;
  };

  // The settled entries, added up: what a replay adds for them without looking
  // at one.
  struct RestingRetained {
    size_t members = 0, draws = 0, emissive = 0;
    std::array<uint32_t, 32> cutGroups{}; // entries by InstanceDescription::cutGroup - 1
    std::array<uint32_t, 8> cameraCull{}; // and by each cameraCull bit
    bool operator==(const RestingRetained &) const = default;
  };
  // The entries resolved from one mesh or material, by handle and resolution:
  // one that resolved again since is listed no more, and swept out once the
  // list has doubled.
  struct RetainedUsers {
    std::vector<std::pair<uint64_t, uint64_t>> entries;
    size_t sweepAt = 32;
  };

  // Whether every record of a retained instance can be traced through the
  // persistent static set: static, traced, not animated, rigid and not a
  // streamed lineage. Such records have no per-frame UV animation, so their
  // trace inputs (emitters included) change only with the records.
  bool staticTraceEligible(const std::vector<Draw> &records);
} // namespace remix::scene
