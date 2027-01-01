//!variant raster_composite.comp
//!> NUMOS_HAZE_V3=0
//!variant raster_composite_v3.comp
//!> NUMOS_HAZE_V3=1
//!variant raster_composite_v3_tables.comp
//!> NUMOS_HAZE_V3=1 HAZE_TABLES=1
//!variant raster_composite_v3_cloud_fog.comp
//!> NUMOS_HAZE_V3=1 HAZE_TABLES=1 ATMOSPHERE_HAZE_CLOUD_FOG_SHORTCUT=1
//!end-variants
// NUMOS over the raster renderer's frame, which is display-referred and
// cannot be written here: per pixel, what the target is multiplied by (the
// air's and clouds' transmittance) and what is then added (the sky, the
// clouds' light and the air's in-scatter, exposed and tone mapped). The
// composite is affine in the colour behind it, so its result over black is
// the addition and over white less that is the transmittance.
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
[[vk::binding(29)]] ConstantBuffer<CloudLensArgs> cloudLens;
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
[[vk::binding(21)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> addition;
[[vk::binding(27)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> transmittance;
// The deepest surface of each haze froxel column, for the near field's depth-aware upsample.
[[vk::binding(28)]] Texture2D<float> apTileDepth;
#if NUMOS_HAZE_V3
[[vk::binding(32)]] Texture2D<float4> hazeReference;
[[vk::binding(33)]] Texture3D<float4> hazeFarSun;
[[vk::binding(34)]] Texture2DArray<float4> hazeShapingAtlas;
[[vk::binding(35)]] SamplerState hazeShapingSampler;
[[vk::binding(36)]] ConstantBuffer<HazeFogVolumeList> hazeVolumes;
[[vk::binding(37)]] StructuredBuffer<uint2> hazeVolumeMask;
#endif

// gameSky: 0 hidden (NUMOS's sky replaces the miss), 1 under (the game's sky
// stays behind the clouds and air), 2 over (sky pixels are left alone).
// flags: reserved (zero).
struct RasterCompositePush
{
  uint width;
  uint height;
  uint frameIndex;
  uint zUp;
  float missDepth;
  float exposure; // NUMOS radiance to the display's
  uint gameSky;
  uint flags;
};
[[vk::push_constant]] ConstantBuffer<RasterCompositePush> push;

#if NUMOS_HAZE_V3
// The clouds and the haze over the radiance, and over black as well when
// `both`: they are worked out once and laid twice.
vec3 composite(Camera view, AtmosphereArgs args, uint2 pixel, bool miss, float viewDistance, vec3 radiance, bool both,
               out vec3 overBlack)
{
  const NumosCloudComposite cloud = numosEvaluateCloud(view, args, cloudRender, cloudDepth, apFarScatter,
                                                       apFarTransmittance, apSampler, pixel,
                                                       /*alphaBlendSurfaceValid=*/false, 0.0f, 0.0f,
                                                       /*performedPSR=*/false);
  vec3 alphaBlend = vec3(0.0f), foreground = vec3(0.0f);
  vec4 cloudOverPixel;
  numosLayCloud(cloud, 0.0f, vec3(1.0f), radiance, alphaBlend, foreground, cloudOverPixel);
  vec3 inScatter, transmittance, nearInScatter;
  numosApplyHaze(view, args, /*hostSkyOverride=*/false, apNearScatter, hazeReference,
                 args.apHazeMode == kHazeModeReference, apFarScatter, apFarTransmittance, hazeFarSun, apFroxelAux,
                 apSampler, apLights, apLightClusters, hazeShapingAtlas, hazeShapingSampler, hazeVolumes,
                 hazeVolumeMask, apTileDepth, pixel, miss, viewDistance, vec3(1.0f), vec3(1.0f), cloudOverPixel,
                 radiance, inScatter, transmittance, nearInScatter);
  overBlack = vec3(0.0f);
  if (both)
  {
    numosLayCloud(cloud, 0.0f, vec3(1.0f), overBlack, alphaBlend, foreground, cloudOverPixel);
    numosApplySameHaze(vec3(1.0f), vec3(1.0f), cloudOverPixel, overBlack);
  }
  return radiance;
}
#else
vec3 composite(Camera view, AtmosphereArgs args, uint2 pixel, bool miss, float viewDistance, vec3 radiance)
{
  vec3 alphaBlend = vec3(0.0f), foreground = vec3(0.0f);
  vec4 cloudOverPixel;
  numosApplyCloudComposite(view, args, cloudRender, cloudDepth, apFarScatter, apFarTransmittance, apSampler,
                           pixel, miss, viewDistance, 0.0f, vec3(1.0f), radiance, alphaBlend,
                           /*alphaBlendSurfaceValid=*/false, 0.0f, foreground, 0.0f, /*performedPSR=*/false,
                           cloudOverPixel);
  numosApplyAerialPerspective(view, args, /*hostSkyOverride=*/false, apNearScatter, apTileDepth, apFarScatter,
                              apFarTransmittance, apFroxelAux, apLights, apLightClusters, apSampler, pixel, miss,
                              viewDistance, vec3(1.0f), vec3(1.0f), cloudOverPixel, radiance);
  return radiance;
}

vec3 composite(Camera view, AtmosphereArgs args, uint2 pixel, bool miss, float viewDistance, vec3 radiance, bool both,
               out vec3 overBlack)
{
  overBlack = both ? composite(view, args, pixel, miss, viewDistance, vec3(0.0f)) : vec3(0.0f);
  return composite(view, args, pixel, miss, viewDistance, radiance);
}
#endif

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (pixel.x >= push.width || pixel.y >= push.height)
  {
    return;
  }
  const AtmosphereArgs args = atmosphereArgs;
  const Camera view = camera;
  const float viewZ = linearViewZ[pixel];
  const bool miss = viewZ >= push.missDepth;
  if (miss && push.gameSky == 2u)
  {
    addition[pixel] = vec4(0.0f);
    transmittance[pixel] = vec4(1.0f);
    return;
  }
  const vec2 uv = cameraPixelCoordinateToScreenUV(view, ivec2(pixel));
  const CameraDirections ray = cameraScreenUVToDirection(view, uv, true);
  const float forwardPerDistance = max(abs(cameraScreenUVToDirection(view, uv, false).viewDirection.z), 1e-6f);
  const float viewDistance = miss ? 0.0f : viewZ / forwardPerDistance;
  // Over NUMOS's own sky the result is all addition; over the target it is
  // told apart by laying it over white and black.
  const bool ownSky = miss && push.gameSky == 0u;
  vec3 behind = vec3(1.0f);
  if (ownSky)
  {
    // Through a lens the sky is the one its magnified ray sees, as the screen clouds'.
    vec3 skyDirection = ray.worldDirection;
    uint lens = kCloudLensNone;
    if (cloudLens.lensMask != 0u)
    {
      lens = cloudLensFind(cloudLens.lensMask, 0u, cameraGetWorldPosition(view), ray.worldDirection);
    }
    if (lens != kCloudLensNone)
    {
      skyDirection = cloudLensMagnify(cloudLens.lenses[lens], ray.worldDirection);
    }
    behind = evalSkyRadiance(skyDirection, args, pixel, push.frameIndex, push.zUp != 0u,
                             /*isPrimaryRay=*/true, /*applySkyIndirectRadianceScale=*/false,
                             /*skyDisks=*/NUMOS_SKY_DISKS_ALL);
  }
  vec3 overBlack;
  const vec3 over = composite(view, args, pixel, miss, viewDistance, behind, !ownSky, overBlack);
  vec3 added = ownSky ? over : overBlack;
  vec3 kept = ownSky ? vec3(0.0f) : saturate(over - overBlack);
  // Exposed and tone mapped toward the display's range.
  added = max(added, vec3(0.0f)) * push.exposure;
  added = added / (1.0f + added);
  // The display-referred target blends encoded values (gamma 2.2).
  added = pow(added, vec3(1.0f / 2.2f));
  kept = pow(kept, vec3(1.0f / 2.2f));
  addition[pixel] = vec4(added, 1.0f);
  transmittance[pixel] = vec4(kept, 1.0f);
}
