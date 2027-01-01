#pragma once
#include "scene/types.h"
#include <remix/remix_native_ext.h>

namespace remix::trace {
  struct InstanceInput {
    uint64_t id = 0, geometry = 0;
    uint32_t sub = 0, customIndex = 0;
    scene::Matrix model = scene::identity();
    float diagonal = 0;
    uint64_t boundsRevision = 0;
    // No surface of the instance is double-sided (doubleSided belongs to the
    // whole instance). Selects hardware facing culling; see instanceFlags.
    bool oneSided = false;
    // Every surface is a blended, non-decal layer (glass, sprites): the
    // instance carries blendedInstanceMask, which shadow and bounce rays may
    // exclude (rtx.native.pathtrace.skipBlendedSecondaryRays).
    bool blended = false;
    // A view model (Draw::viewModel): viewModelInstanceMask only.
    bool viewModel = false;
    // Draw::reflectionOnly: reflectionOnlyInstanceMask only.
    bool reflectionOnly = false;
    // Every surface is a decal (paint): decalInstanceMask only, which
    // shadow and light-visibility rays exclude (they pass paint anyway).
    bool decal = false;
    // A wound cut (remixapi_InstanceInfoWoundCutEXT): every candidate is
    // tested (FORCE_NO_OPAQUE), whatever its geometry's opacity.
    bool noOpaque = false;
    // Only camera rays meet it: every surface is a standalone ray portal's
    // opening (Material::rayPortal without rayPortalOverOpaque) or its draw is
    // camera-only (remixapi_InstanceInfoCameraOnlyEXT). cameraOnlyInstanceMask.
    bool cameraOnly = false;
    // A body whose light of the sun is traced (caustics_policy.h): its surfaces
    // in the table from customIndex on (0: none), its bounds (low, high) and
    // radius about their centre, in mesh units, and what it does: bends the
    // light, reflects it, reflects it where a ray first meets it alone (metal, a
    // flat pane; a hollow body also from its inside).
    static constexpr uint8_t causticBends = 1, causticReflects = 2, causticOnce = 4;
    uint32_t causticSurfaces = 0;
    std::array<float, 6> causticBounds{};
    float causticRadius = 0;
    uint8_t causticKinds = 0;
    // No ray meets it, the raster primary pass alone draws it (the water's
    // spray, Draw::waterSpray: its drops fly apart, and rays through a
    // refitted structure of thousands would test nearly every one).
    bool rasterOnly = false;
    bool operator==(const InstanceInput &) const = default;
  };
  // VkGeometryInstanceFlagBitsKHR values (static_assert-ed in tlas.cpp):
  // TRIANGLE_FACING_CULL_DISABLE, TRIANGLE_FRONT_COUNTERCLOCKWISE and FORCE_NO_OPAQUE.
  constexpr uint32_t instanceFacingCullDisable = 1, instanceFrontCounterClockwise = 2, instanceForceNoOpaque = 8;
  // An instance's flags: the model's handedness selects the front face (the
  // face rayQueryGetIntersectionFrontFaceEXT reports). Without hardware face
  // culling every instance disables facing culling and the shaders reject
  // one-sided back faces; with it (rtx.native.pathtrace.hardwareFaceCulling)
  // one-sided instances leave that to gl_RayFlagsCullBackFacingTrianglesEXT,
  // which culls exactly the triangles whose front-face query would be false.
  inline uint32_t instanceFlags(const InstanceInput &input, bool hardwareFaceCulling) {
    const auto &m = input.model;
    const float det =
        m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
    return (hardwareFaceCulling && input.oneSided ? 0u : instanceFacingCullDisable) |
           (det > 0 ? instanceFrontCounterClockwise : 0u) | (input.noOpaque ? instanceForceNoOpaque : 0u);
  }
  struct TlasPolicy {
    std::vector<InstanceInput> previous, built;
    uint32_t refits = 0;
    bool initialized = false;
    // NONE + unchanged means no GPU work; NONE + changed means an UPDATE.
    uint32_t reason(const std::vector<InstanceInput> &inputs, bool dynamic, bool force) const;
    bool changed(const std::vector<InstanceInput> &inputs) const;
    void commit(const std::vector<InstanceInput> &inputs, uint32_t reason);
  };
  // Instance masks: the separate static and dynamic TLASes keep every bit but
  // the view models'; the combined one tags its parts so a query could select
  // either (every query includes both, as the two traversals did).
  // View models: only camera rays (and rays of paths that start on one)
  // include this bit; no other instance carries it.
  constexpr uint8_t viewModelInstanceMask = 64;
  // Reflection-only instances (Draw::reflectionOnly): only bounce and screen
  // camera rays include these bits; no other instance carries them. Blended
  // reflection-only instances carry their own bit so skipBlendedSecondaryRays
  // excludes them from bounce and shadow rays just like ordinary blended
  // instances while screen cameras still see them. Reflection-only paint
  // carries decalInstanceMask instead (pathtrace.comp closest() gates it).
  constexpr uint8_t reflectionOnlyInstanceMask = 16;
  constexpr uint8_t reflectionOnlyBlendedInstanceMask = 2;
  // The opaque world, which NUMOS's sky traces for the haze's shadows and its
  // ground probes: NUMOS's shaders hard-code this bit (OBJECT_MASK_OPAQUE).
  // Blended, decal, view-model and reflection-only instances lack it.
  constexpr uint8_t skyOccluderInstanceMask = 8;
  // Standalone ray portal openings and camera-only instances
  // (remixapi_InstanceInfoCameraOnlyEXT): only camera rays include this bit
  // (they teleport at an opening); shadow, light-visibility and bounce rays
  // pass through, as through the open doorway an opening stands in.
  constexpr uint8_t cameraOnlyInstanceMask = 128;
  constexpr uint8_t allInstancesMask =
                        0xff & ~viewModelInstanceMask & ~reflectionOnlyInstanceMask & ~reflectionOnlyBlendedInstanceMask,
                    opaqueInstanceMask = 1, staticInstanceMask = 1, dynamicInstanceMask = 1, blendedInstanceMask = 4,
                    decalInstanceMask = 32;
  inline uint8_t instanceMask(bool combined, bool /*dynamic*/) {
    return !combined ? allInstancesMask : opaqueInstanceMask | skyOccluderInstanceMask;
  }
  // rtx.native.pathtrace.combinedTlas: one TLAS over the static instances
  // followed by the dynamic ones. Any static change rebuilds it (as it
  // rebuilds the static TLAS); the dynamic part follows the dynamic TLAS
  // policy: refit when only transforms moved, rebuild for membership,
  // geometry, the refit limit, displacement or a forced rebuild.
  struct CombinedTlasPolicy {
    TlasPolicy staticPart, dynamicPart;
    uint64_t staticGeneration = 0; // the static prefix generation staticPart holds; 0: compare
    enum Action { None, Update, Build };
    struct Decision {
      Action action = None;
      uint32_t reason = REMIXAPI_REBUILD_NONE_EXT;
      bool staticChanged = false;
    };
    // generation: nonzero when staticInputs are the frame tables' static prefix
    // of that generation; a generation already committed is not compared again.
    Decision decide(const std::vector<InstanceInput> &staticInputs, uint64_t generation,
                    const std::vector<InstanceInput> &dynamicInputs, bool force) const;
    // After the decided work (none, refit or build) was recorded.
    void commit(const std::vector<InstanceInput> &staticInputs, uint64_t generation,
                const std::vector<InstanceInput> &dynamicInputs, const Decision &decision);
  };
} // namespace remix::trace
