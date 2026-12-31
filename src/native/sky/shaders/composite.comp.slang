//!variant composite.comp
//!> NUMOS_HAZE_V3=0
//!variant composite_v3.comp
//!> NUMOS_HAZE_V3=1
//!variant composite_v3_tables.comp
//!> NUMOS_HAZE_V3=1 HAZE_TABLES=1
//!variant composite_v3_cloud_fog.comp
//!> NUMOS_HAZE_V3=1 HAZE_TABLES=1 ATMOSPHERE_HAZE_CLOUD_FOG_SHORTCUT=1
//!end-variants
// NUMOS over the path tracer's composed frame (render resolution, before the
// upscaler), in place: the sky with its sun and moon disks where the camera
// ray left the scene, then the screen clouds and the air in front of every
// pixel. Scene radiance is NUMOS radiance times push.scale.
[[vk::binding(0)]] Texture2D AtmosphereTransmittanceLut;
[[vk::binding(1)]] Texture2D AtmosphereMultiscatteringLut;
[[vk::binding(2)]] Texture2D AtmosphereSkyViewLut;
[[vk::binding(3)]] SamplerState AtmosphereSkyViewSampler;
[[vk::binding(4)]] Texture2D<float4> AtmosphereCloudSkyTransmittanceLut;
[[vk::binding(5)]] Texture3D<float2> AtmosphereCloudShadowMap;
[[vk::binding(6)]] SamplerState AtmosphereCloudNoise3DSampler;
[[vk::binding(7)]] Texture2D<float4> AtmosphereCloudSecondaryLut;
[[vk::binding(8)]] Texture2DArray BlueNoise;
#define ATMOSPHERE_AVAILABLE
[[vk::binding(22)]] StructuredBuffer<uint> NightSkyStarCells;
[[vk::binding(23)]] StructuredBuffer<float4> NightSkyStars;
[[vk::binding(24)]] StructuredBuffer<uint> NightSkyMilkyWay;
[[vk::binding(25)]] Texture2D<float4> NightSkyStarlightLow;
[[vk::binding(26)]] Texture2D<float4> NightSkyMoon;
#define NIGHT_SKY_AVAILABLE
// ATMOSPHERE_TRANSMITTANCE_LUT_AVAILABLE stays undefined, which leaves out the
// planet's ground on purpose: game terrain or nothing covers the lower half.
#ifdef HAZE_TABLES
// Tables NUMOS fills while their settings are on; its arguments keep the
// readers off the stand-ins, and the sky fog's off one this small.
[[vk::binding(39)]] Texture2D<float4> AtmosphereFogLightTable;
#define ATMOSPHERE_FOG_LIGHT_TABLE_AVAILABLE
[[vk::binding(40)]] Texture3D<float> AtmosphereHazeRollNoise;
#define ATMOSPHERE_HAZE_ROLL_NOISE_AVAILABLE
[[vk::binding(41)]] Texture2D<float4> AtmosphereHazeSkyFogLut;
#define ATMOSPHERE_HAZE_SKY_FOG_LUT_AVAILABLE
#endif

#include "numos/host/numos_host.slangh"

// The game's magnifier lenses (remixapi_SetSkyLensEXT): this frame's half of NUMOS's table.
#include "numos/lib/cloud_lens.h"
[[vk::binding(28)]] ConstantBuffer<CloudLensArgs> cloudLens;
#include "numos/lib/cloud_lens.slangh"

[[vk::binding(9)]] ConstantBuffer<AtmosphereArgs> atmosphereArgs;
[[vk::binding(10)]] ConstantBuffer<Camera> camera;
[[vk::binding(11)]] Texture2D<float4> cloudRender;
[[vk::binding(12)]] Texture2D<float4> cloudDepth;
[[vk::binding(13)]] Texture3D<float4> apNearScatter;
[[vk::binding(14)]] Texture3D<float4> apFarScatter;
[[vk::binding(15)]] Texture3D<float4> apFarTransmittance;
[[vk::binding(16)]] Texture3D<float4> apFroxelAux;
[[vk::binding(17)]] StructuredBuffer<AerialPerspectiveLight> apLights;
[[vk::binding(18)]] StructuredBuffer<uint> apLightClusters;
[[vk::binding(19)]] SamplerState apSampler;
[[vk::binding(20)]] Texture2D<float> linearViewZ;
[[vk::binding(21)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> color;
// The deepest surface of each haze froxel column, for the near field's depth-aware upsample.
[[vk::binding(27)]] Texture2D<float> apTileDepth;
#if NUMOS_HAZE_V3
[[vk::binding(32)]] Texture2D<float4> hazeReference;
[[vk::binding(33)]] Texture3D<float4> hazeFarSun;
[[vk::binding(34)]] Texture2DArray<float4> hazeShapingAtlas;
[[vk::binding(35)]] SamplerState hazeShapingSampler;
[[vk::binding(36)]] ConstantBuffer<HazeFogVolumeList> hazeVolumes;
[[vk::binding(37)]] StructuredBuffer<uint2> hazeVolumeMask;
// The open sky's fog per direction (environment.comp.slang), for the pixels
// of a screen whose camera sees the sky.
[[vk::binding(38)]] Texture2D<float4> environmentFog;
#endif
// With flags bit 0: what the frame laid over its sky. sheetTransmittance is
// the transmittance of everything in front of the background (sheets, fog,
// a medium around the camera), background the sky the frame composed behind
// them. Where the camera ray leaves the scene the frame is
//   input = front + sheetTransmittance * background,
// and NUMOS takes the background's place behind the sheets, not the sheets'.
[[vk::binding(29)]] Texture2D<float4> sheetTransmittance;
[[vk::binding(30)]] Texture2D<float4> background;
[[vk::binding(31)]] Texture2D<float4> screenPosition;

// gameSky: 0 hidden (NUMOS's sky replaces the miss), 1 under (the game's sky
// stays behind the clouds and air), 2 over (sky pixels are left alone).
// flags: bit 0, sheetTransmittance and background are bound; bit 1,
// screenPosition is; bit 2, the camera is inside water or another medium,
// which the v3 haze does not fill.
struct CompositePush
{
  uint width;
  uint height;
  uint frameIndex;
  uint zUp;
  float missDepth;
  float scale;
  uint gameSky;
  uint flags;
};
[[vk::push_constant]] ConstantBuffer<CompositePush> push;

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= push.width || pixel.y >= push.height)
  {
    return;
  }
  const AtmosphereArgs args = atmosphereArgs;
  const float viewZ = linearViewZ[pixel];
  const bool miss = viewZ >= push.missDepth;
  float3 screenRay = float3(0.0f);
  bool screenMiss = false;
  if ((push.flags & 2u) != 0u)
  {
    const float4 screen = screenPosition[pixel];
    screenRay = screen.xyz;
    screenMiss = screen.w < 0.0f && dot(screenRay, screenRay) > 0.5f;
  }
  const bool skyPixel = miss || screenMiss;
  if (skyPixel && push.gameSky == 2u)
  {
    return;
  }
  const vec4 input = color[pixel];
  const float scale = max(push.scale, 1e-30f);
  // The tracer's camera ray through this pixel, jittered as its sample was.
  const vec2 uv = cameraPixelCoordinateToScreenUV(camera, ivec2(pixel));
  const CameraDirections ray = cameraScreenUVToDirection(camera, uv, true);
  // The composite helpers turn the distance back into view depth along the
  // unjittered ray.
  const float forwardPerDistance = max(abs(cameraScreenUVToDirection(camera, uv, false).viewDirection.z), 1e-6f);
  const float viewDistance = miss ? 0.0f : viewZ / forwardPerDistance;
  vec3 radiance = input.rgb / scale;
  // Glass, water, fog or the water around the camera in front of the sky:
  // NUMOS goes behind them (their transmittance) and their own light stays
  // in front, instead of the sky replacing the whole pixel.
  const bool layered = skyPixel && (push.flags & 1u) != 0u;
  vec3 front = vec3(0.0f), through = vec3(1.0f);
  if (layered)
  {
    const vec3 behind = max(background[pixel].rgb, vec3(0.0f));
    through = clamp(sheetTransmittance[pixel].rgb, vec3(0.0f), vec3(1.0f));
    front = max(input.rgb - through * behind, vec3(0.0f)) / scale;
    radiance = behind / scale;
  }
  if (skyPixel && push.gameSky == 0u)
  {
    // Through a lens the sky is the one its magnified ray sees, as the screen clouds'.
    vec3 skyDirection = screenMiss ? normalize(screenRay) : ray.worldDirection;
    uint lens = kCloudLensNone;
    if (!screenMiss && cloudLens.lensMask != 0u)
    {
      lens = cloudLensFind(cloudLens.lensMask, 0u, cameraGetWorldPosition(camera), ray.worldDirection);
    }
    if (lens != kCloudLensNone)
    {
      skyDirection = cloudLensMagnify(cloudLens.lenses[lens], ray.worldDirection);
    }
    // The cloud composite below covers the disks.
    radiance = evalSkyRadiance(skyDirection, args, pixel, push.frameIndex, push.zUp != 0u,
                               /*isPrimaryRay=*/true, /*applySkyIndirectRadianceScale=*/false,
                               /*skyDisks=*/NUMOS_SKY_DISKS_ALL);
    if (screenMiss && args.cloudSecondaryLutEnable != 0u)
    {
      const vec3 directionYUp = normalize(worldToAtmosphereYUp(skyDirection, push.zUp != 0u,
                                                               args.flipUpAxis != 0u));
      const vec4 cloud = sampleCloudDomeLutSmooth(AtmosphereCloudSecondaryLut, AtmosphereSkyViewSampler,
                                                  cloudDomeDirToUv(directionYUp), 0.0f);
      radiance = radiance * cloud.a + cloud.rgb;
    }
#if NUMOS_HAZE_V3
    if (screenMiss)
    {
      // In the map's frame, Y up (environment.comp.slang).
      const vec3 d = normalize(push.zUp != 0u ? vec3(skyDirection.x, skyDirection.z, -skyDirection.y) : skyDirection);
      const vec2 fogUv = vec2(atan2(d.z, d.x) / (2.0f * kPi) + 0.5f, acos(clamp(d.y, -1.0f, 1.0f)) / kPi);
      const vec4 fog = environmentFog.SampleLevel(apSampler, fogUv, 0.0f);
      radiance = radiance * fog.a + fog.rgb;
    }
#endif
  }
  vec3 alphaBlend = vec3(0.0f), foreground = vec3(0.0f);
  vec4 cloudOverPixel;
  if (screenMiss)
  {
    cloudOverPixel = vec4(0.0f);
  }
  else
  {
    numosApplyCloudComposite(camera, args, cloudRender, cloudDepth, apFarScatter, apFarTransmittance, apSampler,
                             pixel, miss, viewDistance, 0.0f, vec3(1.0f), radiance, alphaBlend,
                             /*alphaBlendSurfaceValid=*/false, 0.0f, foreground, 0.0f, /*performedPSR=*/false,
                             cloudOverPixel);
  }
#if NUMOS_HAZE_V3
  // In front of a screen that shows its camera's sky, the air up to the
  // screen where its depth is known.
  if (!(screenMiss && miss))
  {
    vec3 inScatter, transmittance, nearInScatter;
    numosApplyHaze(camera, args, /*hostSkyOverride=*/(push.flags & 4u) != 0u, apNearScatter, hazeReference,
                   args.apHazeMode == kHazeModeReference, apFarScatter, apFarTransmittance, hazeFarSun, apFroxelAux,
                   apSampler, apLights, apLightClusters, hazeShapingAtlas, hazeShapingSampler, hazeVolumes,
                   hazeVolumeMask, apTileDepth, pixel, miss, viewDistance, vec3(1.0f), vec3(1.0f), cloudOverPixel,
                   radiance, inScatter, transmittance, nearInScatter);
  }
#else
  if (!screenMiss)
  {
    numosApplyAerialPerspective(camera, args, /*hostSkyOverride=*/false, apNearScatter, apTileDepth, apFarScatter,
                                apFarTransmittance, apFroxelAux, apLights, apLightClusters, apSampler, pixel, miss,
                                viewDistance, vec3(1.0f), vec3(1.0f), cloudOverPixel, radiance);
  }
#endif
  if (layered)
  {
    radiance = front + through * max(radiance, vec3(0.0f));
  }
  color[pixel] = vec4(max(radiance, vec3(0.0f)) * scale, input.a);
}
