#include <remix/remix_native_ext.h>
#include <remix/remix_bake_ext.h>
#include <remix/remix_editor_ext.h>
#include <remix/remix_usd_ext.h>
#include <remix/remix_particles_ext.h>
#include <remix/remix_raw_light_ext.h>
#include <remix/remix_texture_link_ext.h>
#if defined(_WIN32)
#include "windows_layout.h"
#else
#include "posix_layout.h"
#endif
_Static_assert(REMIXAPI_VERSION_MINOR == 1003, "ABI line");
_Static_assert(sizeof(remixapi_LightInfoBakingEXT) == 24, "Optional light baking hint ABI");
_Static_assert(offsetof(remixapi_LightInfoBakingEXT, hint) == 16, "Light baking hint alignment");
_Static_assert(sizeof(remixapi_BakeSceneInfoEXT) == 56, "Bake scene extension ABI");
_Static_assert(sizeof(remixapi_BakeSceneBoundsInfoEXT) == 80, "Bake scene bounds extension ABI");
_Static_assert(offsetof(remixapi_BakeSceneBoundsInfoEXT, minimum) == 56, "Bake scene bounds alignment");
_Static_assert(sizeof(remixapi_BakeSurfaceChartEXT) == 40, "Bake surface chart extension ABI");
_Static_assert(offsetof(remixapi_BakeSurfaceChartEXT, texcoords) == 32, "Bake chart coordinate alignment");
_Static_assert(sizeof(remixapi_BakeSceneSurfacesInfoEXT) == 104, "Bake surfaces descriptor ABI");
_Static_assert(offsetof(remixapi_BakeSceneSurfacesInfoEXT, charts) == 96, "Bake chart array alignment");
_Static_assert(sizeof(remixapi_BakeStatisticsEXT) == 272, "Bake statistics extension ABI");
_Static_assert(offsetof(remixapi_BakeStatisticsEXT, reflectionRequested) == 256, "Bake statistics reflection readiness alignment");
_Static_assert(offsetof(remixapi_BakeSceneInfoEXT, instances) == 40, "Bake scene array alignment");
_Static_assert(sizeof(remixapi_MaterialInfoEmissionEXT) == 24, "Material emission extension ABI");
_Static_assert(offsetof(remixapi_MaterialInfoEmissionEXT, suppressLightGeneration) == 16,
               "Material emission policy alignment");
_Static_assert(sizeof(remixapi_CameraEnvironmentEXT) == 32, "Camera environment ABI");
_Static_assert(offsetof(remixapi_CameraEnvironmentEXT, enabled) == 16, "Camera environment enabled");
_Static_assert(offsetof(remixapi_CameraEnvironmentEXT, radiance) == 20, "Camera environment radiance");
_Static_assert(sizeof(remixapi_SharcStatisticsEXT) == 344, "SHARC statistics ABI");
_Static_assert(offsetof(remixapi_SharcStatisticsEXT, memoryBytes) == 48, "SHARC statistics alignment");
_Static_assert(sizeof(remixapi_ShadowStatisticsEXT) == 312, "Shadow statistics ABI");
_Static_assert(offsetof(remixapi_ShadowStatisticsEXT, renderedFrames) == 32, "Shadow statistics alignment");
_Static_assert(sizeof(remixapi_LocalLightStatisticsEXT) == 344, "Local light statistics ABI");
_Static_assert(sizeof(remixapi_LocalLightGuidingStatisticsEXT) == 320, "Local guiding statistics ABI");
_Static_assert(sizeof(remixapi_LocalLightSetStatisticsEXT) == 184, "Local light set statistics ABI");
_Static_assert(offsetof(remixapi_LocalLightSetStatisticsEXT, builds) == 32, "Local light set statistics alignment");
_Static_assert(offsetof(remixapi_LocalLightGuidingStatisticsEXT, renderedFrames) == 32, "Local guiding alignment");
_Static_assert(offsetof(remixapi_LocalLightStatisticsEXT, generation) == 40, "Local light statistics alignment");
_Static_assert(offsetof(remixapi_EditorSharedFrame, device_uuid) == 24, "Device UUID offset");
#if defined(_WIN32)
_Static_assert(sizeof(remixapi_EditorSharedFrame) == 64, "Shared frame version 1 ABI");
_Static_assert(offsetof(remixapi_EditorSharedFrame, memory_handle) == 40, "Shared memory handle offset");
_Static_assert(sizeof(remixapi_EditorSharedFrame2) == 88, "Shared frame version 2 ABI");
_Static_assert(offsetof(remixapi_EditorSharedFrame2, depth_memory_handle) == 80, "Shared depth handle offset");
_Static_assert(sizeof(remixapi_EditorSharedFrame3) == 112, "Shared frame version 3 ABI");
#else
_Static_assert(sizeof(remixapi_EditorSharedFrame) == 56, "Shared frame version 1 ABI");
_Static_assert(offsetof(remixapi_EditorSharedFrame, memory_fd) == 40, "Shared memory FD offset");
_Static_assert(sizeof(remixapi_EditorSharedFrame2) == 72, "Shared frame version 2 ABI");
_Static_assert(offsetof(remixapi_EditorSharedFrame2, depth_memory_fd) == 68, "Shared depth FD offset");
_Static_assert(sizeof(remixapi_EditorSharedFrame3) == 88, "Shared frame version 3 ABI");
_Static_assert(sizeof(remixapi_EditorHostWindowEXT) == 24, "Editor host window ABI");
#endif
_Static_assert(sizeof(remixapi_EditorStartupEXT) == 32, "Editor startup extension ABI");
_Static_assert(sizeof(remixapi_MaterialNormalEncodingEXT) == 24, "Normal encoding ABI");
_Static_assert(sizeof(remixapi_MaterialPbrChannelEXT) == 24, "PBR channel ABI");
_Static_assert(sizeof(remixapi_MaterialPbrRemapEXT) == 64, "PBR remap ABI");
_Static_assert(sizeof(remixapi_MaterialNormalScrollEXT) == 48, "Normal scroll ABI");
_Static_assert(sizeof(remixapi_MaterialNormalFlowEXT) == 72 && offsetof(remixapi_MaterialNormalFlowEXT, flowU) == 32 &&
                   offsetof(remixapi_MaterialNormalFlowEXT, strength) == 68,
               "Normal flow ABI");
_Static_assert(sizeof(remixapi_MaterialIridescenceEXT) == 64, "Iridescence ABI");
_Static_assert(sizeof(remixapi_MaterialSubsurfaceWeightEXT) == 24, "Subsurface weight ABI");
_Static_assert(offsetof(remixapi_MaterialSubsurfaceWeightEXT, weight) == 16, "Subsurface weight");
_Static_assert(sizeof(remixapi_MaterialOpenPbrEXT) == 232, "OpenPBR ABI");
_Static_assert(offsetof(remixapi_MaterialOpenPbrEXT, baseWeight) == 16 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, coatWeight) == 48 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, fuzzRoughness) == 92 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, weightTexture) == 96 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, tintTexture) == 104 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, coatRoughnessAnisotropy) == 112 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, transmissionDispersionAbbeNumber) == 140 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, baseColor) == 144 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, specularTexture) == 160 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, coatNormalTexture) == 184 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, coatTangentRotation) == 192 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, coatTangentTexture) == 200 &&
                   offsetof(remixapi_MaterialOpenPbrEXT, scatterTexture) == 224,
               "OpenPBR fields");
_Static_assert(sizeof(remixapi_CameraMediumEXT) == 40, "Camera medium ABI");
_Static_assert(sizeof(remixapi_USDLoadOptionsEXT) == 32, "USD load version 1 ABI");
_Static_assert(sizeof(remixapi_USDDrawOptionsEXT) == 16, "USD draw version 1 ABI");
_Static_assert(sizeof(remixapi_USDDiagnosticsEXT) == 1088, "USD diagnostics version 1 ABI");
_Static_assert(sizeof(remixapi_HostShaderBindingEXT) == 8, "Host shader binding ABI");
_Static_assert(sizeof(remixapi_HostShaderInfoEXT) == 56, "Host shader info ABI");
_Static_assert(sizeof(remixapi_HostPassBufferEXT) == 24, "Host pass buffer ABI");
_Static_assert(sizeof(remixapi_HostPassSamplerEXT) == 32, "Host pass sampler ABI");
_Static_assert(sizeof(remixapi_HostPassVertexBindingEXT) == 16, "Host pass vertex binding ABI");
_Static_assert(sizeof(remixapi_HostPassAttributeEXT) == 16, "Host pass attribute ABI");
_Static_assert(sizeof(remixapi_HostPassEXT) == 272, "Host pass ABI");
_Static_assert(sizeof(remixapi_HostPassListEXT) == 32, "Host pass list ABI");
_Static_assert(sizeof(remixapi_HostPassListFlagsEXT) == 32, "Host pass list flags ABI");
_Static_assert(sizeof(remixapi_HostPassStatisticsEXT) == 88, "Host pass statistics ABI");
_Static_assert(offsetof(remixapi_HostPassStatisticsEXT, passFlags) == 80, "Host pass statistics pass flags");
_Static_assert(offsetof(remixapi_HostPassStatisticsEXT, always) == 72, "Host pass statistics version 1 size");
_Static_assert(sizeof(remixapi_InstanceInfoWireframeEXT) == 24, "Wireframe instance ABI");
_Static_assert(sizeof(remixapi_MaterialBakeBoundaryEXT) == 24, "Smooth bake boundary ABI");
_Static_assert(sizeof(remixapi_BakeSceneReflectionsInfoEXT) == 128, "Reflection seed descriptor ABI");
_Static_assert(sizeof(remixapi_MaterialPortalRimEXT) == 32, "Portal rim material ABI");
_Static_assert(sizeof(remixapi_MaterialSolidEnergyEXT) == 72, "Solid energy material ABI");
_Static_assert(offsetof(remixapi_MaterialSolidEnergyEXT, intensity) == 32, "Solid energy material intensity");
_Static_assert(sizeof(remixapi_ParticleEmitterInfoEXT) == 232, "Particle emitter ABI");
_Static_assert(offsetof(remixapi_ParticleEmitterInfoEXT, transform) == 40, "Particle emitter transform");
_Static_assert(offsetof(remixapi_ParticleEmitterInfoEXT, colorStart) == 168, "Particle emitter colours");
_Static_assert(offsetof(remixapi_ParticleEmitterInfoEXT, texture) == 216, "Particle emitter texture");
_Static_assert(sizeof(remixapi_ParticleStatisticsEXT) == 56, "Particle statistics ABI");
#if UINTPTR_MAX > 0xffffffffu
_Static_assert(sizeof(remixapi_StartupAdapterEXT) == 40, "Startup adapter ABI");
_Static_assert(offsetof(remixapi_StartupAdapterEXT, uuid) == 24, "Startup adapter UUID");
_Static_assert(sizeof(remixapi_RawLightOutputEXT) == 136, "Raw light output ABI");
_Static_assert(offsetof(remixapi_RawLightOutputEXT, handleType) == 132, "Raw light output version 1 size");
_Static_assert(sizeof(remixapi_RawLightFrameEXT) == 32, "Raw light frame ABI");
_Static_assert(sizeof(remixapi_RawLightStatusEXT) == 304, "Raw light status ABI");
_Static_assert(sizeof(remixapi_TextureLinkInfoEXT) == 48, "Texture link ABI");
_Static_assert(offsetof(remixapi_TextureLinkInfoEXT, handleType) == 40, "Texture link version 1 size");
_Static_assert(sizeof(remixapi_TextureLinkCopyEXT) == 48, "Texture link copy ABI");
_Static_assert(sizeof(remixapi_LinkedTextureInfoEXT) == 40, "Linked texture ABI");
#endif
int main(void) { return 0; }
