#include "color.glsl"
struct Vertex { vec4 position; vec4 uv; vec4 color; };
vec3 vertexNormal(Vertex v) { return vec3(v.position.w,v.uv.zw); }
vec3 shadingNormal(vec3 n,vec3 geometric,vec3 wo) {
  if(any(isnan(n))||any(isinf(n))||dot(n,n)<1e-12)return geometric;
  n=normalize(n);
  if(dot(n,geometric)<0)n=-n;
  return dot(n,wo)>1e-4?n:geometric;
}
layout(buffer_reference, std430, buffer_reference_align=16) readonly buffer Vertices { Vertex v[]; };
layout(buffer_reference, std430, buffer_reference_align=4) readonly buffer Indices { uint i[]; };
const uint measuredSheetMaterialFlag = 32768u;
struct Surface {
  Vertices vertices;
  Indices indices;
  vec4 tint;
  vec4 uv;
  vec4 factor;
  uvec4 state; // texture operations, compare, reference bits, flags
  uvec4 textureState; // texture index; w: texture motion (textureShift)
  uint64_t triangleMap;
  Indices traceIndices;
  uint64_t previousVertices;
  uvec2 debugIdentity;
  mat4 previousModel;
  vec4 emission;
  vec4 pbr;
  uvec4 pbrTextures;
  // scene::MaterialDecode: x flags (self-illumination, measured sheet, etc.).
  uvec4 material;
  // A thin film (frame_tables.h filmFields): strength (0: none), film index,
  // thickness in nm, structural colour; then half2(min, max) of the thickness
  // map's range, half2(flow amplitude, scale), flow speed, and the map + 1
  // with albedo alpha as thickness in bit 31 (iridescence.glsl).
  vec4 film;
  uvec4 filmMaps;
  // Subsurface scattering (frame_tables.h subsurfaceFields): each channel's
  // radius in metres, the weight (0: none); transmittance, anisotropy; single
  // scattering albedo, measurement distance (a profile's: its largest sample
  // radius in metres); the maps + 1 (transmittance, thickness, radius or
  // single scattering albedo), the kind (1 a profile, 2 thin opaque).
  vec4 subsurface,subsurfaceColor,subsurfaceThin;
  uvec4 subsurfaceMaps;
  // A gradient map's burn (frame_tables.h gradientFields): x its slot + 1 |
  // half strength << 16 (0 none).
  uvec4 gradient;
  // Post-evaluation PBR adjustments (Material PBR editor / overrides):
  // pbrScaleBias: roughnessScale, roughnessBias, metallicScale, metallicBias
  // pbrSurface:   albedoBias (r, g, b), normalStrength
  vec4 pbrScaleBias;
  vec4 pbrSurface;
  // SCCR displacement (frame_tables.h reliefFields): x the relief field's
  // slot + 1 (bits 0-15) | cones in G (bit 16) | shell eligible (bit 17)
  // (0: not displaced); y, z float bits of displace in and out; w the hex
  // tiling (hex_tiling.glsl; 0: off).
  // shell: the mesh's shell data (relief_shell.glsl; 0: none).
  uvec4 relief;
  uint64_t shell, shellReserved;
  // The draw's object-to-world transform this frame (frame_tables.h).
  mat4 model;
  // remixapi_MaterialOpenPbrEXT (frame_tables.h layerFields; zero without it).
  uvec4 layers0,layers1,layers2,layers3,layers4;
};
// Shading reads the AS index order directly. Only debug identity needs the
// original triangle mapping; motion still addresses the original vertex array.
uint originalTriangle(Surface s,uint triangle) {
  return s.triangleMap==0?triangle:Indices(s.triangleMap).i[triangle];
}
// A scrolling texture's motion on a triangle (frame_tables.h textureMotion),
// in the mesh's units: the point whose UVs differ by the surface's shift, from
// the triangle's edges e1, e2 and their UV differences d1, d2.
vec3 textureShift(Surface s,vec3 e1,vec3 e2,vec2 d1,vec2 d2) {
  float det=d1.x*d2.y-d1.y*d2.x;
  if(s.textureState.w==0u||abs(det)<1e-12)return vec3(0);
  vec2 shift=unpackHalf2x16(s.textureState.w);
  return ((e1*d2.y-e2*d1.y)*shift.x+(e2*d1.x-e1*d2.x)*shift.y)/det;
}
layout(set=0,binding=2,std430) readonly buffer Surfaces { Surface surfaces[]; };
#include "openpbr.glsl"
layout(set=0,binding=3,std140) uniform Frame {
  mat4 inverseCamera;
  mat4 camera;
  vec4 eye;
  vec4 lightDirection;
  vec4 lightRadiance; // w: the sun's scale in volumetric media (volume.glsl)
  uvec4 config; // samples, indirect bounces, random sequence, accumulated frames
  uvec4 target; // width, height, structure mask, raster primary visibility
  vec4 jitter; // primary offset; z water reuse; w blue-noise sun/local bits
  vec4 skyRadiance; // linear uniform environment; w reserved
  uint64_t sharcHash, sharcAccumulation, sharcResolved, sharcCounters;
  uvec4 sharcConfig; // bits (1 active, 2 dynamic surfaces, 4 glossy surfaces, 8 no footprint test on queries), capacity, update downscale, debug view
  vec4 sharcGrid; // scene scale, update sample limit (multiple of the cell's mean; 0 none), accumulation frames, stale frames
  vec4 sharcPreviousCamera;
  vec4 sun;
  uint64_t lightNodes, lightEmitters;
  uvec4 localConfig; // active lights, samples, generation low, generation high + adaptive (bit 31) + guide spheres (bit 30) + soft spheres (bit 29)
  vec4 localScale; // radiance multiplier, reach, guiding requested, inverse reach squared
  uint64_t lightGuideRead, lightGuideWrite;
  uvec4 lightGuideConfig; // capacity, node count, inverse cell size (float bits), leaf remap entries this frame
  uint64_t torchNodes, torchEmitters, emissiveNodes, emissiveEmitters;
  uvec4 splitLocal;
  uint64_t reuseRead, reuseWrite;
  uvec4 reuseConfig;
  uint64_t indirectResults, blueNoise;
  vec4 firefly; // outgoing local direct / indirect luminance limits; meter guide; middle-grey radiance (0.18 / exposure)
  uvec4 pathConfig; // adaptive termination, minimum completed bounces, sheet flags (1 traced indirect, 2 local lights; bits 8-12 sky rays at a first surface), secondary ray mask (bits 0-7; bit 8: a view model is traced; bit 9: thin films off)
  vec4 domeTransform[3];
  uint64_t visibilityNodes, visibilityLeaves, visibilityTable, movedLights;
  uvec4 visibilityConfig; // table row words, moved light count, table nodes, terminator lift max doubled area (units², float bits)
  vec4 visibilityProbe; // world units: x probe offset above the surface, y decal attachment distance; z texture footprint scale (render/output size); w ray offset (ULPs)
  uint64_t restirCurrent, restirHistoryRead, restirHistoryWrite, restirRemap;
  uvec4 restirConfig; // candidates, spatial samples (bits 8-15: after a disocclusion), temporal M cap, flags (1 initial visibility)
  vec4 restirParams; // spatial radius (pixels), emitter count, boiling filter strength, contact gap (world units)
  uint64_t regirRead, regirWrite, regirSlots;
  uint64_t caustics; // caustics: strength, contrast (visibility.glsl causticTint)
  uvec4 regirConfig; // cell capacity, slots per cell, cells per world unit (float bits), active
  uint64_t orcaTable, lightCookies; // lightCookies: each cookie slot's texture + 1
  uvec4 orcaConfig; // entry capacity, sparse tile size, voxel levels, active
  vec4 orcaParams; // smallest voxel (world units), level growth, minimum samples, maximum relative error (0: any)
  uvec4 cutConfig; // first cut coverage texture + 1 (0: nothing cuts), coverage textures
  uvec4 cutSlots; // four bits per mask group (1..32): its coverage texture (from the first) + 1, or 0
  uint64_t cameraNodes, cameraLeaves; // visibility partition nodes; a bit per leaf, set where the camera sees it
  uvec4 cameraCull; // active camera culling (1 back faces, 2 visibility), probe distance before a surface (float bits)
  uint64_t sparseList, sparseCount; // sparse rendering: selected pixels, their count and dispatch
  uvec4 sparseConfig; // sparse rendering active, threshold levels passed of 256, sheet resolve active (pathtrace.comp SheetBehinds), reserved
  uint64_t volumeGrid; // volumetrics (volume.glsl): the cells of every level
  float animationTime, upAxis; // seconds (wrapped), for scrolling maps; the world's up axis (0 x, 1 y, 2 z)
  uvec4 volumeConfig; // bit 0 a medium is marched, bit 1 the cells are lit for overlays alone, bit 2 they take reflected light; cells per side, levels, update interval (frames); x 0 y 1: raster fog (volume_policy.h rasterFog)
  uvec4 volumeFrame; // update counter, history samples, march steps, reset
  vec4 volumeParams; // smallest cell (world units), march distance, scattered light scale, base height
  vec4 volumeMedium; // scattering albedo; extinction per world unit
  vec4 volumeHeight; // up axis; density falloff per world unit above the base height (0: uniform)
  vec4 volumeEye, volumePrevious; // the windows' centre this frame and last
  vec4 cameraMedium; // remixapi_CameraMediumEXT: transmittance colour, measurement distance (0: in air)
  uint64_t sheetResults; // SheetResults: the sheet lighting pass's transport
  uint64_t skyGuideRead; // sky guiding: last frame's learned sky directions (0: none)
  uint64_t skyGuideWrite;
  uint64_t iesProfiles; // IES profiles (scene/ies.h): 256 floats each

  uvec4 skyGuideConfig; // slot capacity, cells per world unit (float bits), guided share (float bits), active
  mat4 inverseCameraRelative; // camera rays: world = point.xyz / point.w + eye.xyz
  uint64_t localProbeRead, localProbeWrite; // local occlusion probes: last frame's (0: none), this frame's
  vec4 localProbeParams; // movingShadowBlur, shadowTerminatorSoften (1/0), emissiveSpecularRoughness, terminator lift max length (units; 0 off)
  vec4 volumeLightScales; // volumetrics: sun, lights, emissive surfaces, sky
  vec4 cloudShadow[3]; // rows: world position (w 1) to the sky's cloud shadow box, (u, v, slice) in [0, 1]
  uvec4 cloudShadowConfig; // its texture + 1 (0: no cloud shadow), slices, reserved
  uvec4 srgbTextures[32]; // a bit per texture slot: sRGB-encoded texels (stored UNORM), decoded with pow 2.2
  uvec4 pathDebug; // path inspector: record buffer address (x low, y high), pixel (x | y << 16; ~0 none), capacity
  vec4 screenCameras[32]; // remixapi_CameraScreensEXT, 4 per slot: position (w: 1 set, +2 moved), right and up (half extents), forward
  uint64_t sheetMaterials; // Optional measured-sheet optics, keyed by albedo descriptor.
  uint64_t woundVertices; float subsurfaceUnits,subsurfaceThickness; // remixapi_InstanceInfoWoundCutEXT: WoundVertex per wounded vertex (vertex-wound.comp)
  vec4 rayPortals[32]; // remixapi_MaterialInfoPortalEXT, 4 per index: the map to the partner (3 rows), the front's normal (w: 1 open pair, +2 moved)
  uvec4 rayPortalConfig; // teleports per camera ray, exit offset (float bits, world units), reserved
  vec4 rayPortalPlanes[2]; // per index: dot(front normal, p) at its opening's plane (local x = 0)
  uint64_t wavefrontPaths; uint wavefrontStride,wavefrontFlags; // wavefront indirect records (pathtrace.comp WavefrontPlanes), plane stride in 16 bytes, bit 0: shadow queue
  uint64_t primaryLocal; // split primary results (pathtrace.comp PrimaryLocals; 0: one launch)
  uint64_t sheetTiles; // the sheet passes' tiles (pathtrace.comp SheetTiles; 0: they launch over the screen)
  vec4 previousRayPortals[32]; // rayPortals as the previous traced frame had them (zero: the pair was closed)
  vec4 volumeShafts[160]; // remixapi_DrawVolumeShaftsEXT, 5 per shaft (volume_policy.h packVolumeShaft)
  uvec4 volumeShaftConfig; // shafts drawn, reserved
  vec4 volumeNoise; // raster fog noise (pathtrace.comp rasterFogDensity): strength (0 off), cells per world unit, reach (world units), fog colour samples
  vec4 volumeNoiseOffset; // the wind's offset in the noise's cells (wrapped by 512); w the warp's phase in its cells (wrapped by 256)
  vec4 volumeNoiseSun; // the sun glow's noise: the wind's offset in its cells, w its cells per world unit (0: the fog's noise)
  vec4 volumeNoiseDetail; // octaves, warp (in the noise's cells), radians a pixel spans, reserved
  // SCCR displacement (pathtrace/gpu.h, relief.glsl; zero: off): flags and
  // budgets; depth factors and scales; step LOD, curvature, zero plane,
  // indirect shadow footprint; the shell's hand-off distance.
  uvec4 reliefConfig;
  vec4 reliefDepth, reliefParams, reliefShell;
  // Compacted fallback pixel list written by INDIRECT_FAST_PASS and
  // indirect-dispatched by INDIRECT_PASS (0: single-launch indirect pass).
  uint64_t indirectFallback; uint indirectFallbackPad0, indirectFallbackPad1;
} frame;
// Instance mask bit of view models (pathtrace/tlas_policy.h).
const uint viewModelInstanceMask=64u;
// Instance mask bit of reflection-only instances (the player's own body):
// bounce rays see them, camera rays do not, shadow and light-visibility rays
// only with rtx.native.pathtrace.playerModelShadows (pathConfig.w bit 16).
// Blended reflection-only instances carry their own bit so
// skipBlendedSecondaryRays excludes them from bounce and shadow rays too.
const uint reflectionOnlyInstanceMask=16u;
const uint reflectionOnlyBlendedInstanceMask=2u;
const uint blendedInstanceMask=4u;
// Set when the camera's primary surface is a view model: the rays of its path
// see view models too (they shadow themselves); every other ray passes them.
bool viewModelPath=false;
// The instance mask of shadow, light-visibility and bounce rays.
uint secondaryMask(){return (frame.pathConfig.w&0xffu)|(viewModelPath?viewModelInstanceMask:0u);}
uint reflectionOnlySecondaryMask(){return reflectionOnlyInstanceMask|((frame.pathConfig.w&blendedInstanceMask)>>1);}
// Bounce (reflection and indirect) rays: the secondary mask plus reflection-only instances,
// except on a view model's path: the player's own body, drawn around the camera, flickered in
// the weapon's reflections and bounced light onto it.
uint bounceMask(){return secondaryMask()|(viewModelPath?0u:reflectionOnlySecondaryMask());}
// Shadow and light-visibility rays pass paint (each query skips decal
// surfaces): instances of decals alone are left out of their traversal, so a
// ray leaving a painted wall does not visit every quad of paint above it.
const uint decalInstanceMask=32u;
// With playerModelShadows the player's own body shadows the scene, not the
// view model it holds (the hand is inside that body).
// Nor does it shadow a light it carries (light_bvh.glsl carriedLight): set for
// the ray to one.
bool shadowWithoutPlayer=false;
uint shadowMask(){return (secondaryMask()&~decalInstanceMask)|((frame.pathConfig.w&0x10000u)!=0u&&!viewModelPath&&!shadowWithoutPlayer?reflectionOnlySecondaryMask():0u);}
layout(set=0,binding=6) uniform sampler2D textures[4096];
// remixapi_InstanceInfoMaskEXT CUT: the camera does not see a surface where
// its mask group's coverage is set (state.w bits 16-21: the group). Coverage
// is one output-resolution texture per cutting group, zero or one.
// Bit i: coverage texture i is set at uv (the unjittered screen position of
// the camera sample), so the hole's edge is sampled like a geometry edge.
uint cutCoverage(vec2 uv) {
  uint bits=0u;
  for(uint i=0u;i<frame.cutConfig.y;++i) {
    uint index=frame.cutConfig.x-1u+i;
    ivec2 size=textureSize(textures[nonuniformEXT(index)],0);
    if(texelFetch(textures[nonuniformEXT(index)],clamp(ivec2(floor(uv*vec2(size))),ivec2(0),size-1),0).r>0)bits|=1u<<i;
  }
  return bits;
}
// A surface with these state flags (Surface.state.w) is hidden from a camera
// sample with these coverage bits.
bool cutSurface(uint flags,uint bits) {
  uint group=(flags>>16)&63u;
  if(bits==0u||group==0u)return false;
  uint slot=(frame.cutSlots[(group-1u)>>3]>>(((group-1u)&7u)*4u))&15u;
  return slot!=0u&&((bits>>(slot-1u))&1u)!=0u;
}
// Shadow-ray origins on smooth-shaded low-poly meshes (Hanika 2021, "Hacking
// the Shadow Terminator", Ray Tracing Gems II ch. 4): a point on a flat
// triangle lies below the smooth surface its vertex normals describe, and its
// shadow rays meet the neighbouring triangles (a faceted terminator). Each
// vertex's tangent plane lifts the point where it lies below it; their
// barycentric blend is where shadow rays start. Returned as the height along
// the triangle's normal ng (facing the viewer); 0 on flat geometry, and equal
// on both triangles at a shared edge. As dxvk-remix (rtx.shadowTerminator):
// the offset is at most maxLength long, and fades out on triangles whose
// doubled area grows from half of maxArea to maxArea, where it would leak
// light (large walls with vertex normals averaged across their corners).
// Lengths in world units (frame.localProbeParams.w, visibilityConfig.w).
// horizon: the plane light sampling's diffuse lobe ends at (materialLobes):
// the smooth normal there, faded to ng with the offset. Light below the
// triangle but above the smooth surface's horizon reaches it through the
// shadow ray (single-sided back faces do not block it), so the terminator
// follows the smooth shading instead of the triangles facing away.
float terminatorLift(vec3 p0,vec3 p1,vec3 p2,vec3 n0,vec3 n1,vec3 n2,vec3 b,vec3 ng,float maxLength,float maxArea,out vec3 horizon) {
  vec3 p=b.x*p0+b.y*p1+b.z*p2;
  n0=dot(n0,ng)<0?-n0:n0;n1=dot(n1,ng)<0?-n1:n1;n2=dot(n2,ng)<0?-n2:n2;
  vec3 lifted=-(b.x*min(0.,dot(p-p0,n0))*n0+b.y*min(0.,dot(p-p1,n1))*n1+b.z*min(0.,dot(p-p2,n2))*n2);
  float length2=dot(lifted,lifted);
  if(length2>maxLength*maxLength)lifted*=maxLength*inversesqrt(length2);
  float scale=1-smoothstep(.5*maxArea,maxArea,length(cross(p1-p0,p2-p0)));
  vec3 smoothNormal=b.x*n0+b.y*n1+b.z*n2;
  horizon=dot(smoothNormal,smoothNormal)>1e-12?normalize(mix(ng,normalize(smoothNormal),scale)):ng;
  return scale*max(dot(lifted,ng),0.);
}
// Where a secondary ray (shadow, bounce, light visibility) starts looking:
// past rtx.native.pathtrace.contactGap (frame.restirParams.w), within half
// its length. Camera rays see everything.
float contactGap(float maximum) { return min(frame.restirParams.w,.5*maximum); }
// remixapi_InstanceInfoCameraCullingEXT (state.w bits 9-10: back faces,
// visibility): what rays along the camera's lines of sight skip of a surface
// that every other ray meets whole.
struct CameraNode { vec4 plane; ivec4 children; };
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer CameraNodes { CameraNode data[]; };
layout(buffer_reference,std430,buffer_reference_align=4) readonly buffer CameraLeaves { uint data[]; };
// Whether p lies in a leaf of the host's partition that the camera's cluster
// does not see (leaves without a cluster are seen).
bool cameraUnseen(vec3 p) {
  CameraNodes nodes=CameraNodes(frame.cameraNodes);
  int index=0;
  for(uint guard=0u;guard<1024u&&index>=0;++guard) {
    CameraNode node=nodes.data[index];
    index=dot(node.plane.xyz,p)-node.plane.w>=0?node.children.x:node.children.y;
  }
  if(index>=0)return false;
  uint leaf=uint(-1-index);
  return ((CameraLeaves(frame.cameraLeaves).data[leaf>>5]>>(leaf&31u))&1u)==0u;
}
// A camera ray (origin, unit direction) meets a surface with these state
// flags at distance t, on its front face or not: hidden from it? The ray is
// located just before the surface, where it is still in the space it came
// through: a line of sight within the visible set never loses its surface.
bool cameraCulled(uint flags,bool front,vec3 origin,vec3 direction,float t) {
  uint cull=(flags>>9)&frame.cameraCull.x;
  if(cull==0u)return false;
  if((cull&1u)!=0u&&!front)return true;
  return (cull&2u)!=0u&&cameraUnseen(origin+direction*max(t-uintBitsToFloat(frame.cameraCull.y),0.));
}
// UV change per output pixel along two footprint axes at the surface being
// shaded (ray differentials, or dFdx/dFdy when rasterized). Zero selects the
// finest mip: visibility tests during traversal keep full-resolution coverage.
vec2 uvGradX=vec2(0),uvGradY=vec2(0);
// A texel of texture slot `index` as linear colour: the slot's sRGB-encoded
// texels (frame.srgbTextures) decoded with gamma 2.2, as filtered.
vec4 slotTexel(uint index,vec4 texel) {
  return decodeColorTexel(texel,((frame.srgbTextures[index>>7u][(index>>5u)&3u]>>(index&31u))&1u)!=0u);
}
// A material texture at mesh UV `uv`, filtered over the footprint.
vec4 materialTexel(Surface s,uint index,vec2 uv) {
  return slotTexel(index,textureGrad(textures[nonuniformEXT(index)],uv*s.uv.xy+s.uv.zw,uvGradX*s.uv.xy,uvGradY*s.uv.xy));
}
#include "hex_tiling.glsl"
// remixapi_MaterialHexTilingEXT: whether the material's colour, roughness and
// metallic maps are read through hexagonal cells; its normal map alone.
// (frame.pathConfig.w bit 17: hex tiling off, rtx.native.pathtrace.hexTiling.)
bool hexTiled(Surface s) { return s.relief.w!=0u&&(s.relief.w&hexNormalsAlone)==0u&&(frame.pathConfig.w&0x20000u)==0u; }
#if defined(INDIRECT_PASS) || defined(SHARC_UPDATE_PASS) || defined(ORCA_SPARSE_PASS)
// A bounce nearly always passes straight through water, where its normal counts
// for nothing: it reads the map untiled.
bool hexNormals(Surface s) { return hexTiled(s); }
#else
bool hexNormals(Surface s) { return s.relief.w!=0u&&(frame.pathConfig.w&0x20000u)==0u; }
#endif
// One cell's read of texture slot `index`, k the footprint's scale: as stored.
vec4 hexRead(Surface s,uint index,HexCell c,float k) {
  return textureGrad(textures[nonuniformEXT(index)],c.uv,hexTurn(c.turn,uvGradX*s.uv.xy*k),hexTurn(c.turn,uvGradY*s.uv.xy*k));
}
// The cells at the texture coordinates `at` (mesh UV through s.uv). Where the
// material has a relief field (displacement), the higher cell wins a border.
HexCells hexAt(Surface s,vec2 at) {
  HexCells h=hexCells(s.relief.w,at);
  float influence=hexHeights(s.relief.w);
  uint field=s.relief.x&0xffffu;
  if(influence>0&&field!=0u&&h.margin<=0) {
    vec3 heights=vec3(0);
    [[dont_unroll]] for(int i=0;i<3;++i)if(h.weight[i]>0)heights[i]=hexRead(s,field-1u,hexCell(s.relief.w,h,at,i),1).r;
    h.weight=hexHigher(h.weight,heights,influence);
  }
  return h;
}
// materialTexel through the cells: mixed by weight as a filter mixes texels.
vec4 hexTexel(Surface s,uint index,vec2 uv) {
  vec2 at=uv*s.uv.xy+s.uv.zw;
  HexCells h=hexAt(s,at);
  vec4 sum=vec4(0);
  [[dont_unroll]] for(int i=0;i<3;++i)if(h.weight[i]>0)sum+=h.weight[i]*hexRead(s,index,hexCell(s.relief.w,h,at,i),1);
  return slotTexel(index,sum);
}
// A map of the material that hex tiling covers.
vec4 tiledTexel(Surface s,uint index,vec2 uv) { return hexTiled(s)?hexTexel(s,index,uv):materialTexel(s,index,uv); }
vec2 intersectionUV(Surface s, uint triangle, vec2 bary) {
  uint base = triangle * 3;
  return s.vertices.v[s.indices.i[base]].uv.xy * (1 - bary.x - bary.y) +
      s.vertices.v[s.indices.i[base + 1]].uv.xy * bary.x + s.vertices.v[s.indices.i[base + 2]].uv.xy * bary.y;
}
vec3 environmentRadiance(vec3 direction) {
  if(frame.skyRadiance.w<=0)return frame.skyRadiance.rgb;
  vec3 d=normalize(vec3(dot(frame.domeTransform[0].xyz,direction),dot(frame.domeTransform[1].xyz,direction),dot(frame.domeTransform[2].xyz,direction)));
  vec2 uv=vec2(atan(d.z,d.x)/(2*3.14159265359)+.5,acos(clamp(d.y,-1,1))/3.14159265359);
  uint index=uint(frame.skyRadiance.w)-1;
  return frame.skyRadiance.rgb*slotTexel(index,textureLod(textures[nonuniformEXT(index)],uv,0)).rgb;
}
// The clouds' transmittance toward the sun at p (the NUMOS sky's cloud
// shadow box, its edge beyond it): horizontal slices side by side, blended
// between the two around p's height.
float cloudShadow(vec3 p) {
  if(frame.cloudShadowConfig.x==0u)return 1;
  vec3 box=clamp(vec3(dot(frame.cloudShadow[0],vec4(p,1)),dot(frame.cloudShadow[1],vec4(p,1)),dot(frame.cloudShadow[2],vec4(p,1))),0,1);
  float slices=float(frame.cloudShadowConfig.y),slice=box.z*(slices-1),lower=min(floor(slice),slices-2);
  // Inside each slice, half a texel from its sides.
  vec2 size=vec2(textureSize(textures[nonuniformEXT(frame.cloudShadowConfig.x-1u)],0));
  float u=clamp(box.x,.5*slices/size.x,1-.5*slices/size.x);
  uint index=frame.cloudShadowConfig.x-1u;
  float a=textureLod(textures[nonuniformEXT(index)],vec2((u+lower)/slices,box.y),0).r;
  float b=textureLod(textures[nonuniformEXT(index)],vec2((u+lower+1)/slices,box.y),0).r;
  return mix(a,b,clamp(slice-lower,0,1));
}
// Perceptual roughness and metalness; albedo is the linear material colour.
// A roughness (map 0) or metallic (1) texel's value (frame_tables.h
// materialFields: remixapi_MaterialPbrRemapEXT).
float materialMapValue(Surface s,uint map,vec4 texel) {
  uint bits=s.material.w>>(8*map);
  if((bits&128u)==0)return texel.r;
  float x=texel[bits&3u];
  if((bits&4u)!=0)x=1-x;
  x=pow(max(x,1e-6),float((s.material.w>>(16+8*map))&255u)/16);
  float v=s.pbr[map]+uintBitsToFloat(s.material[1+map])*x;
  return (bits&8u)!=0?sqrt(sqrt(2/(max(v,0)+2))):v;
}
// A material's metal colour (remixapi_MaterialMetalColorEXT, unorm8 RGB in
// pbr.w), w 1; zero without one (Hit.metal, brdf.glsl hitF0).
vec4 materialMetal(Surface s) {
  return (s.material.x&256u)!=0?vec4(unpackUnorm4x8(floatBitsToUint(s.pbr.w)).rgb,1):vec4(0);
}
// The roughness map's texel at uv: with a blur (remixapi_MaterialPbrBlurEXT,
// 1/16 mips in pbr.w's high byte) no sharper than that mip.
vec4 materialRoughnessTexel(Surface s,uint index,vec2 uv) {
  if((s.material.x&512u)==0||hexTiled(s))return tiledTexel(s,index,uv);
  vec2 size=vec2(textureSize(textures[nonuniformEXT(index)],0));
  vec2 gx=uvGradX*s.uv.xy*size,gy=uvGradY*s.uv.xy*size;
  float lod=max(.5*log2(max(max(dot(gx,gx),dot(gy,gy)),1e-12)),float(floatBitsToUint(s.pbr.w)>>24)/16);
  return slotTexel(index,textureLod(textures[nonuniformEXT(index)],uv*s.uv.xy+s.uv.zw,lod));
}
vec2 materialParameters(Surface s,vec2 uv,inout vec3 albedo) {
  float metallic=s.pbrTextures.y==0?s.pbr.y:materialMapValue(s,1,tiledTexel(s,s.pbrTextures.y-1,uv));
  float roughness=s.pbrTextures.x==0?s.pbr.x:materialMapValue(s,0,materialRoughnessTexel(s,s.pbrTextures.x-1,uv));
  roughness=roughness*s.pbrScaleBias.x+s.pbrScaleBias.y;
  metallic=metallic*s.pbrScaleBias.z+s.pbrScaleBias.w;
  return clamp(vec2(roughness,metallic),0,1);
}
// As materialTexel, at UVs scaled by k (the footprint scales with them).
vec4 materialTexelScaled(Surface s,uint index,vec2 uv,float k) {
  return slotTexel(index,textureGrad(textures[nonuniformEXT(index)],uv*s.uv.xy+s.uv.zw,uvGradX*s.uv.xy*k,uvGradY*s.uv.xy*k));
}
// remixapi_InstanceInfoWoundCutEXT: a surface with a wound has its record's
// table index in textureState.y (frame_tables.h woundFields). Each of its
// vertices was evaluated at its bind pose this frame (vertex-wound.comp): w,
// h and the halves whose q is missing there (bit 0: e1's, bit 1: el's).
// woundValue: W at an interpolated w, the halves missing at any vertex left
// out (each a fetch of the cut texture's red at the finest mip).
struct WoundVertex { vec4 w; float h; uint missing; vec2 unused; };
layout(buffer_reference, std430, buffer_reference_align=16) readonly buffer WoundVertices { WoundVertex v[]; };
float woundValue(Surface r,vec4 w,uint missing) {
  uint t=r.textureState.x;float value=0;
  if((missing&1u)==0u)value=textureLod(textures[nonuniformEXT(t)],clamp(w.xy,0,1)*r.previousModel[2].xy+r.previousModel[2].zw,0).r;
  if((missing&2u)==0u)value=max(value,textureLod(textures[nonuniformEXT(t)],clamp(w.zw,0,1)*r.previousModel[3].xy+r.previousModel[3].zw,0).r);
  return value;
}
bool woundCut(Surface r,float value,float h) { return value>uintBitsToFloat(r.state.z)||h<1; }
// At barycentrics bary of triangle `triangle` (s.indices): whether the point
// is cut away, and W.
bool woundAt(Surface s,uint triangle,vec2 bary,out float value) {
  Surface r=surfaces[s.textureState.y];
  WoundVertices vertices=WoundVertices(frame.woundVertices);
  uint base=triangle*3,first=r.textureState.w;
  vec3 b=vec3(1-bary.x-bary.y,bary);
  vec4 w=vec4(0);float h=0;uint missing=0u;
  for(uint i=0u;i<3u;++i) {
    WoundVertex v=vertices.v[first+s.indices.i[base+i]];
    w+=b[i]*v.w;h+=b[i]*v.h;missing|=v.missing;
  }
  value=woundValue(r,w,missing);
  return woundCut(r,value,h);
}
// The wound term W of the point being shaded (woundAt, or the G-buffer's
// interpolated w), which deepens a gradient map's blood (gradientAlbedo).
float woundTerm=0;
// remixapi_MaterialGradientMapEXT (material.x bit 1024; frame_tables.h
// gradientFields): the albedo texel composited from the albedo texture B (a
// data texture: as stored), its quarter-size sprite, the gradient's skin and
// cloth rows, the detail and the burn texture. Alpha 1 (the material's
// opacity is its tint's). The header's steps, with the fetches their weights
// leave out skipped.
vec4 gradientAlbedo(Surface s,vec2 uv) {
  vec4 b=materialTexel(s,s.textureState.x,uv);
  vec4 sprite=materialTexelScaled(s,s.textureState.x,uv*.5+unpackHalf2x16(s.filmMaps.y),.5);
  uint gradient=s.filmMaps.x&0xffffu,detail=s.filmMaps.x>>16;
  float l=b.a*b.a;
  // Skin (above 1/2) and cloth (below) never both: one row's texel, by
  // |2 B.b - 1|; at 1/2 neither.
  vec2 rows=unpackHalf2x16(floatBitsToUint(s.film.y));
  float row=b.b>.5?rows.x:rows.y;
  vec3 c=mix(vec3(l),slotTexel(gradient,textureLod(textures[nonuniformEXT(gradient)],
    vec2(b.a,(row+.5)/float(textureSize(textures[nonuniformEXT(gradient)],0).y)),0)).rgb,clamp(abs(2*b.b-1),0,1));
  [[dont_flatten]] if(detail!=0u&&sprite.r>.5) {
    vec2 du=unpackHalf2x16(s.filmMaps.z),dv=unpackHalf2x16(s.filmMaps.w);
    uint d=detail-1u;
    vec3 texel=slotTexel(d,textureGrad(textures[nonuniformEXT(d)],vec2(dot(du,uv),dot(dv,uv)),
      vec2(dot(du,uvGradX),dot(dv,uvGradX)),vec2(dot(du,uvGradY),dot(dv,uvGradY)))).rgb;
    c=mix(c,2*l*texel,clamp(2*sprite.r-1,0,1));
  }
  vec2 range=unpackHalf2x16(floatBitsToUint(s.film.z));
  float blood=smoothstep(range.x,range.y,clamp(2*sprite.g-1,0,1)+woundTerm);
  c=min(c*mix(vec3(1),unpackUnorm4x8(floatBitsToUint(s.film.w)).rgb,blood),vec3(1));
  // The burn (gradient.x: its slot + 1 | half strength << 16; 0 none),
  // read at the detail coordinate swapped.
  [[dont_flatten]] if(s.gradient.x>0xffffu) {
    vec2 du=unpackHalf2x16(s.filmMaps.z),dv=unpackHalf2x16(s.filmMaps.w);
    uint u=(s.gradient.x&0xffffu)-1u;
    vec4 burn=slotTexel(u,textureGrad(textures[nonuniformEXT(u)],vec2(dot(dv,uv),dot(du,uv)),
      vec2(dot(dv,uvGradX),dot(du,uvGradX)),vec2(dot(dv,uvGradY),dot(du,uvGradY))));
    float strength=unpackHalf2x16(s.gradient.x).y;
    c=mix(c,burn.rgb,clamp(strength*(2-clamp(2*b.b-1,0,1))+burn.a-1,0,1));
  }
  return vec4(c,1);
}
// remixapi_MaterialPortalRimEXT (material.x bit 2048; frame_tables.h
// portalRimFields): Portal 2's portal rim (PortalRefract $Stage 2), the
// header's steps. The noise N is the albedo texture (as stored; mesh UVs, the
// surface's UV transform left out), the ramp filmMaps.x, the colour scale
// film.y; the opening and the static are the vertex colour's red and green
// (as stored). Returns the coverage a; colour: C (before the emission scale).
bool portalRimSurface(Surface s) { return (s.material.x&2048u)!=0u; }
// The rim's level I and the ramp's attenuation sqrt(P) at uv, given the
// noise term h.
vec2 portalRimLevel(vec2 uv,vec4 vertex,float h) {
  float open=clamp(vertex.r,0.,1.),stat=clamp(vertex.g,0.,1.);
  vec2 c=uv*1.075-.0375;
  float d=length(2*c-1),k=open*open*(3-2*open),r=k*k;
  bool inside=d<=r;
  float e=inside?clamp((d-r+.3)/.3,0.,1.):1-clamp((d-r)*13.3333,0.,1.);
  float edge=e*max(clamp(2.5*k,0.,1.),stat);
  float p=clamp((h-edge+.875)/1.75,0.,1.);p=1-p*p*(3-2*p);
  float q=clamp((1-stat)/max(h,1e-6),0.,1.);q=1-q*q*(3-2*q);
  return vec2(clamp(edge*p+(inside?q:0.),0.,1.),sqrt(p));
}
float portalRim(Surface s,vec2 uv,vec4 vertex,out vec3 colour) {
  // The noise's coordinates, two layers scrolling apart (the texture repeats:
  // the scroll is taken modulo 1).
  float scale=.3/clamp(vertex.r+.001,0.,1.),shift=fract(.0275*frame.animationTime);
  vec2 w=(uv-.5)*scale+.15,a=w+vec2(shift,0),b=w-vec2(shift,0);
  vec2 gx=uvGradX*scale,gy=uvGradY*scale;
  uint noise=s.textureState.x;
  vec2 n1=textureGrad(textures[nonuniformEXT(noise)],a,gx,gy).rg;
  vec2 n2=textureGrad(textures[nonuniformEXT(noise)],b.yx-.02*n1,gx.yx,gy.yx).rg;
  vec2 n3=textureGrad(textures[nonuniformEXT(noise)],a-.02*n2,gx,gy).rg;
  vec2 level=portalRimLevel(uv,vertex,.5*(n2.g+n3.g));
  float x=1.5*level.x*level.y*(.8*pow(abs(uv.y*1.075-.0375),1.5)+.2);
  uint ramp=s.filmMaps.x;
  colour=slotTexel(ramp,textureLod(textures[nonuniformEXT(ramp)],vec2(x,.5),0)).rgb*s.film.y;
  return clamp(1.5*level.x,0.,1.);
}
// remixapi_MaterialSolidEnergyEXT (material.x bit 4096; frame_tables.h
// solidEnergyFields): Portal 2's SolidEnergy (a light bridge), the header's
// steps: B the albedo texture, D1 and D2 the slots in filmMaps.x and .y, at
// mesh UVs (the surface's UV transform left out) moved by the runtime's clock.
// Returns the coverage a; colour: G / a, the emission (a blended sheet's
// composition weighs it by a: G added over what is behind).
bool solidEnergySurface(Surface s) { return (s.material.x&4096u)!=0u; }
float solidEnergy(Surface s,vec2 uv,out vec3 colour) {
  vec2 rates=unpackHalf2x16(floatBitsToUint(s.film.y)),sway=unpackHalf2x16(s.filmMaps.w);
  float t=frame.animationTime;
  // (Offsets taken modulo 1: the textures repeat.)
  vec2 base=uv+fract(unpackHalf2x16(floatBitsToUint(s.film.z))*t);
  vec2 d1=uv+fract(unpackHalf2x16(floatBitsToUint(s.film.w))*t);
  if(rates.y>0)d1.x+=sway.x*(1+sin(6.2831853*fract(t/rates.y)));
  vec2 d2=uv+fract(unpackHalf2x16(s.filmMaps.z)*t);
  vec4 b=slotTexel(s.textureState.x,textureGrad(textures[nonuniformEXT(s.textureState.x)],base,uvGradX,uvGradY));
  uint u1=s.filmMaps.x,u2=s.filmMaps.y;
  vec3 e1=slotTexel(u1,textureGrad(textures[nonuniformEXT(u1)],d1,uvGradX,uvGradY)).rgb;
  vec3 e2=slotTexel(u2,textureGrad(textures[nonuniformEXT(u2)],d2,uvGradX,uvGradY)).rgb;
  vec3 g=(2*b.rgb*e1+e2*e1)*(1+b.a)*rates.x;
  float a=min(.5*max(g.r,max(g.g,g.b)),.5);
  colour=a>0?g/a:vec3(0);
  return a;
}
// The albedo texel at uv: the albedo texture's, or a gradient map's composite.
vec4 albedoTexel(Surface s,vec2 uv) {
  [[dont_flatten]] if((s.material.x&1024u)!=0u)return gradientAlbedo(s,uv);
  return tiledTexel(s,s.textureState.x,uv);
}
mat3 materialBasis(vec3 n,vec3 e1,vec3 e2,vec2 u1,vec2 u2) {
  float det=u1.x*u2.y-u1.y*u2.x;
  vec3 t=abs(det)>1e-10?(e1*u2.y-e2*u1.y)/det:vec3(0);
  t-=n*dot(n,t);
  if(dot(t,t)<1e-12)t=cross(abs(n.z)<.999?vec3(0,0,1):vec3(0,1,0),n);
  t=normalize(t);
  vec3 b=cross(n,t);
  if(abs(det)>1e-10&&dot(b,(e2*u1.x-e1*u2.x)/det)<0)b=-b;
  return mat3(t,b,n);
}
// Source's water along a flow map (remixapi_MaterialNormalFlowEXT;
// frame_tables.h flowFields): two samples of the normal map half a cycle
// apart, moved along the flow and faded out where they start again.
vec3 flowLocalNormal(Surface s,vec2 uv) {
  const vec2 at=uv*s.uv.xy+s.uv.zw,gx=uvGradX*s.uv.xy,gy=uvGradY*s.uv.xy;
  const vec3 rowU=s.subsurfaceColor.xyz,rowV=s.subsurfaceThin.xyz;
  const vec2 rates=unpackHalf2x16(s.subsurfaceMaps.z); // noise scale, cycles a second
  const vec2 flow=textureGrad(textures[nonuniformEXT(s.subsurfaceMaps.x-1)],vec2(dot(rowU,vec3(at,1)),dot(rowV,vec3(at,1))),
                              vec2(dot(rowU.xy,gx),dot(rowV.xy,gx)),vec2(dot(rowU.xy,gy),dot(rowV.xy,gy))).xy*2-1;
  const float noise=textureGrad(textures[nonuniformEXT(s.subsurfaceMaps.y-1)],at*rates.x,gx*rates.x,gy*rates.x).g;
  const float phase0=frame.animationTime*rates.y+noise,phase1=phase0+.5;
  const vec2 moved=flow*s.subsurfaceThin.w;
  const uint map=s.pbrTextures.z-1;
  const vec2 n0=textureGrad(textures[nonuniformEXT(map)],at+moved*fract(phase0)+floor(phase0)*.311,gx,gy).xy;
  const vec2 n1=textureGrad(textures[nonuniformEXT(map)],at+moved*fract(phase1)+floor(phase1)*.311+.5,gx,gy).xy;
  const vec2 n=(mix(n0,n1,abs(2*fract(phase0)-1))*2-1)*s.subsurfaceColor.w*(dot(flow,flow)+.1);
  return vec3(n,sqrt(max(0,1-dot(n,n))));
}
// A normal map's texel as a tangent-space direction (z may be 0 or less).
// Source's water (normal encoding 5) comes here as a direction already.
vec3 decodedNormal(Surface s,vec3 local) {
  // Source's $ssbump: weights of its bump basis directions (bumpBasis[3]).
  if(s.pbrTextures.w==8)local=mat3(.81649658,0,.57735027,-.40824829,.70710678,.57735027,-.40824829,-.70710678,.57735027)*local;
  else if((s.pbrTextures.w&16)==0)local=local*2-1;
  if((s.pbrTextures.w&1)!=0)local.z=sqrt(max(0,1-dot(local.xy,local.xy)));
  if(s.pbrTextures.w==2) { local.xy=vec2(local.x+local.y,local.x-local.y)*.5; local.z=1-abs(local.x)-abs(local.y); }
  if((s.pbrTextures.w&4)!=0)local.y=-local.y;
  return local;
}
// The normal map through hexagonal cells (hexNormals): every cell's normal
// turned back into the surface's tangent frame, mixed by weight. One layer of
// Source's water (uv its coordinates, k its scale) moves together with its
// cells: a wave keeps its way whatever its cell's angle. Such a layer is
// returned as its texels are stored, around 1/2.
vec3 hexNormal(Surface s,vec2 uv,float k,bool water) {
  vec2 at=uv*s.uv.xy+s.uv.zw;
  HexCells h=hexAt(s,at);
  vec3 sum=vec3(0);
  [[dont_unroll]] for(int i=0;i<3;++i)if(h.weight[i]>0) {
    HexCell c=hexCell(s.relief.w,h,at,i);
    vec3 n=hexRead(s,s.pbrTextures.z-1,c,k).xyz;
    n=water?n-.5:decodedNormal(s,n);
    sum+=h.weight[i]*vec3(hexTurnBack(c.turn,n.xy),n.z);
  }
  // Unrelated waves mixed by weight come out flatter: by the length of the
  // weights, their slopes' spread stays what it is within one cell.
  return water?vec3(sum.xy/length(h.weight),sum.z)+.5:sum;
}
// A layer of Source's water: the normal map as stored.
vec3 waterTexel(Surface s,vec2 uv,float k) {
  return hexNormals(s)?hexNormal(s,uv,k,true):materialTexelScaled(s,s.pbrTextures.z-1,uv,k).xyz;
}
// A material's normal map at uv in tangent space, before normalizing (z at
// least .001); zero without a map or where it holds no direction.
vec3 materialLocalNormal(Surface s,vec2 uv) {
  if(s.pbrTextures.z==0)return vec3(0);
  vec3 local;
  if((s.pbrTextures.w&64)!=0)local=decodedNormal(s,flowLocalNormal(s,uv));
  else if((s.pbrTextures.w&16)!=0) {
    // Source's water (normal encoding 5; frame_tables.h materialFields): the
    // map at the UVs its $bumptransform scrolls to, and with multi-texture
    // layers the Water shader's two more samples, averaged.
    float t=frame.animationTime;
    local=waterTexel(s,uv+unpackHalf2x16(s.material.y)*t,1);
    if((s.pbrTextures.w&32)!=0)
      local=(local+waterTexel(s,vec2(uv.x+uv.y,uv.y-uv.x)*.1+unpackHalf2x16(s.material.z)*t,.14142136)+
             waterTexel(s,uv.yx*.45+unpackHalf2x16(s.material.w)*t,.45))/3;
    local=decodedNormal(s,local*2-1);
  } else if(hexNormals(s))local=hexNormal(s,uv,1,false);
  else local=decodedNormal(s,materialTexel(s,s.pbrTextures.z-1,uv).xyz);
  if(dot(local,local)<1e-8)return vec3(0);
  local.xy*=s.pbrSurface.w;
  return vec3(local.xy,max(local.z,.001));
}
vec3 materialNormal(Surface s,vec2 uv,mat3 basis,vec3 wo) {
  vec3 local=materialLocalNormal(s,uv);
  if(local==vec3(0))return basis[2];
  vec3 n=normalize(basis*local);
  // A backfacing mapped normal cannot define a reflective hemisphere for wo.
  return dot(n,wo)>1e-4?n:basis[2];
}
vec2 encodeGeometricNormal(vec3 n) {
  n/=abs(n.x)+abs(n.y)+abs(n.z);
  return n.z>=0?n.xy:(1-abs(n.yx))*mix(vec2(-1),vec2(1),greaterThanEqual(n.xy,vec2(0)));
}
vec3 decodeGeometricNormal(vec2 e) {
  vec3 n=vec3(e,1-abs(e.x)-abs(e.y));
  if(n.z<0)n.xy=(1-abs(n.yx))*mix(vec2(-1),vec2(1),greaterThanEqual(n.xy,vec2(0)));
  return normalize(n);
}
// The G-buffer's previous-position w, as float bits: bit 31 history
// validity; 30..16 the half bits of 1 + the terminator lift (an exponent
// never zero: no denormal for the attachment to flush, no NaN); 15..0 the
// lighting horizon (terminatorLift), octahedral at 8 bits each, 0 where it
// is the triangle's normal. 0 where nothing was drawn.
float packPreviousW(bool valid,float lift,vec3 horizon,vec3 ng) {
  uint e=0u;
  if(dot(horizon,horizon)>.5&&dot(horizon,ng)<.99999) {
    uvec2 q=uvec2(round(clamp(encodeGeometricNormal(horizon)*.5+.5,0.,1.)*254.))+1u;
    e=q.x|q.y<<8;
  }
  return uintBitsToFloat((valid?0x80000000u:0u)|(packHalf2x16(vec2(1+lift))&0x7fffu)<<16|e);
}
void unpackPreviousW(float w,vec3 ng,out bool valid,out float lift,out vec3 horizon) {
  uint bits=floatBitsToUint(w),e=bits&0xffffu;
  valid=bits>>31!=0u;
  lift=max(unpackHalf2x16((bits>>16)&0x7fffu).x-1,0.);
  horizon=e==0u?ng:decodeGeometricNormal((vec2(e&0xffu,e>>8)-1)/254*2-1);
}
vec3 materialEmission(Surface s,vec2 uv) {
  if(!any(greaterThan(s.emission.rgb,vec3(0))))return vec3(0);
  return s.emission.rgb*(s.textureState.z==0?vec3(1):
      materialTexel(s,s.textureState.z-1,uv).rgb);
}
// A display-encoded colour (gamma 2.2) to linear.
vec3 linearColor(vec3 c) {
  return pow(max(c, vec3(0)), vec3(2.2));
}
vec4 arg(uint index, vec4 texel, vec4 vertex, vec4 factor) {
  return index == 1 ? texel : index == 2 ? vertex : index == 3 ? factor : vec4(1);
}
vec4 combine(uint op, vec4 a, vec4 b) { return op == 1 ? a : op == 2 ? b : op == 6 ? min(a+b,vec4(1)) : min(a*b*(op==4||op==7?2:op==5?4:1),vec4(1)); }
// Colour operation 7: the second argument tints the first where the first's
// alpha says so (Source's $blendtintbybasealpha: a player model's coloured parts).
vec4 combineColor(uint op, vec4 a, vec4 b) { return op == 7 ? vec4(mix(a.rgb, min(a.rgb*b.rgb,vec3(1)), a.a), a.a) : combine(op, a, b); }
// Captured alpha blending represents coverage: uncovered texels transmit the
// background unchanged, regardless of their RGB. Only authored thin-sheet
// materials (constant opacity or glass) retain the colored-transmission model.
vec3 transmissionColor(vec3 color, bool tinted) { return tinted ? color : vec3(1); }
// A measured sheet has finite, angle-dependent transmission independent of t.
// Legacy translucent bodies retain their existing segment-distance model. A
// translucent body (frame_tables.h materialFields: refractive index and
// measurement distance in pbr.w) passes its colour to the power of t over the
// measurement distance (the ray's length inside it, as from a surface under
// water), less its Fresnel reflection at normal incidence; any other sheet
// its tinted coverage rule.
// A translucent body's transmittance over a length t inside it, by its
// measurement distance d (frame_tables.h materialFields): its colour to the
// power of t / d; or, d negative (remixapi_MaterialTranslucentFogEXT), Source's
// water fog: nothing coloured on the way, a share 1 - t / |d| passing (the
// rest is the body's own colour, as the water fades into its fog colour).
vec3 bodyTransmittance(vec3 color, float t, float d) {
  return d<0 ? vec3(clamp(1+t/d,0,1)) : pow(clamp(color,vec3(1e-4),vec3(1)),vec3(t/max(d,1e-3)));
}
#include "../../forward/shaders/dielectric.glsl"
struct SheetMaterial { vec4 depth, parameters; };
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer SheetMaterials { SheetMaterial data[]; };
vec2 sheetTintUv(SheetMaterial sheet, vec2 uv) {
  return uv + vec2(sheet.depth.w, sheet.parameters.w) * frame.animationTime;
}
vec3 sheetTransmission(Surface s, vec4 color, uint triangle, vec2 bary, float cosine, float t) {
  // An OpenPBR glass (frame_tables.h layerFields): the share that transmits, through its coat's tint (the
  // constants: a shadow reads no layer maps), and a scattering body's extinction.
  vec3 layers=vec3(1);
  if ((s.layers2.w&512u)!=0u) {
    vec4 coat=unpackUnorm4x8(s.layers0.z);
    layers=unpackUnorm4x8(s.layers2.w).x*mix(vec3(1),unpackUnorm4x8(s.layers0.w).rgb*(1-coat.z*.25),coat.x);
    color.rgb=min(color.rgb,exp(-unpackUnorm4x8(s.layers3.y).rgb));
  }
  if ((s.material.x & measuredSheetMaterialFlag) != 0u && frame.sheetMaterials != 0) {
    SheetMaterial sheet = SheetMaterials(frame.sheetMaterials).data[s.textureState.x];
    // Light visibility has no camera footprint. Do not inherit UV gradients
    // left by shading the receiver; coverage traversal also uses the finest mip.
    vec2 uv = sheetTintUv(sheet, intersectionUV(s, triangle, bary)) * s.uv.xy + s.uv.zw;
    vec3 tint = textureLod(textures[nonuniformEXT(s.textureState.x)], uv, 0).rgb;
    vec3 depth = min(sheet.depth.rgb - log(clamp(tint, vec3(1e-6), vec3(1))) * sheet.parameters.z, vec3(80));
    return layers*dielectricSheet(depth, 1, cosine, 1, sheet.parameters.x).transmission;
  }
  if ((s.state.w&8)!=0 && s.pbr.w!=0) {
    vec2 body=unpackHalf2x16(floatBitsToUint(s.pbr.w));
    float f0=(body.x-1)/(body.x+1);
    return layers*(1-f0*f0)*(body.y<0?vec3(1):bodyTransmittance(color.rgb,t,body.y));
  }
  return layers*transmissionColor(color.rgb,(s.state.w&32)!=0)*(1-color.a);
}
// Candidate intersections need opacity only. In particular, do not linearize
// vertex RGB or evaluate the color combiner before knowing the closest hit.
// Bit 0: the combiner reads the texture; bit 1: it reads vertex alpha.
// remixapi_MaterialBlendModulationEXT (material.x bit 13; frame_tables.h
// blendModulationFields): coverage shaped per texel as Source's
// WorldVertexTransition with a $blendmodulatetexture, by the mask's red (half
// width) and green (centre) at the mesh coordinates through its transform.
bool blendModulated(Surface s) { return (s.material.x&8192u)!=0u; }
// With colour modulation as well (a terrain layer: frame_tables.h
// layerModulationFields), the second texture's alpha multiplies the coverage
// first, and the fields are packed as the second texture's.
bool layerModulated(Surface s) { return (s.material.x&(8192u|65536u))==(8192u|65536u); }
vec2 colorModulationAt(Surface s, vec2 uv) {
  vec2 u=unpackHalf2x16(floatBitsToUint(s.film.y)),o=unpackHalf2x16(floatBitsToUint(s.film.z));
  vec2 v=unpackHalf2x16(floatBitsToUint(s.film.w));
  return vec2(dot(u,uv),dot(v,uv))+o;
}
float blendModulation(Surface s, vec2 uv, float alpha) {
  if(!blendModulated(s))return alpha;
  vec2 at;
  uint maskSlot;
  if(layerModulated(s)) {
    uint second=s.filmMaps.x&0xffffu;
    alpha*=slotTexel(second,textureLod(textures[nonuniformEXT(second)],colorModulationAt(s,uv),0)).a;
    vec2 u=unpackHalf2x16(s.filmMaps.y),o=unpackHalf2x16(s.filmMaps.z),v=unpackHalf2x16(s.filmMaps.w);
    at=vec2(dot(u,uv),dot(v,uv))+o;
    maskSlot=s.filmMaps.x>>16;
  } else {
    at=vec2(dot(s.film.yz,uv)+s.film.w,dot(uintBitsToFloat(s.filmMaps.yz),uv)+uintBitsToFloat(s.filmMaps.w));
    maskSlot=s.filmMaps.x;
  }
  vec2 m=textureLod(textures[nonuniformEXT(maskSlot)],at,0).rg;
  float low=clamp(m.y-m.x,0,1),high=clamp(m.y+m.x,0,1);
  return high>low?smoothstep(low,high,alpha):step(low,alpha);
}
// remixapi_MaterialColorModulationEXT (material.x bit 16; frame_tables.h
// colorModulationFields): the colour a second texture multiplies the
// material's by, at the mesh coordinates through its transform, moved by its
// scroll (the offset taken modulo 1: the texture repeats).
vec3 colorModulation(Surface s, vec2 uv) {
  if((s.material.x&65536u)==0u)return vec3(1);
  vec2 u=unpackHalf2x16(floatBitsToUint(s.film.y)),v=unpackHalf2x16(floatBitsToUint(s.film.w));
  bool layer=layerModulated(s);
  vec2 at=colorModulationAt(s,uv)+(layer?vec2(0):fract(unpackHalf2x16(s.filmMaps.y)*frame.animationTime));
  uint slot=layer?s.filmMaps.x&0xffffu:s.filmMaps.x;
  return slotTexel(slot,textureGrad(textures[nonuniformEXT(slot)],at,vec2(dot(u,uvGradX),dot(v,uvGradX)),
      vec2(dot(u,uvGradY),dot(v,uvGradY)))).rgb;
}
// Which operands the coverage reads: bit 0 the texture (its coordinates),
// bit 1 the vertex alpha. Blend modulation reads the coordinates as well.
uint alphaOperands(Surface s) {
  uint op=s.state.x,first=(op>>8)&3,second=(op>>10)&3,combineOp=((op>>6)&3)|((op>>11)&4);
  uint a=combineOp==2?0u:first,b=combineOp==1?0u:second;
  return uint(a==1||b==1||blendModulated(s))|uint(a==2||b==2)<<1;
}
// materialColor's alpha from the texture's alpha (texel) and the vertex's.
float materialAlphaOf(Surface s, float texel, float vertex) {
  if ((s.state.w&1)!=0) return 1;
  uint op=s.state.x;
  uint first=(op>>8)&3,second=(op>>10)&3;
  float a=first==1?texel:first==2?vertex:first==3?s.factor.a:1;
  float b=second==1?texel:second==2?vertex:second==3?s.factor.a:1;
  uint combineOp=((op>>6)&3)|((op>>11)&4);
  float alpha=(combineOp==1?a:combineOp==2?b:combineOp==6?min(a+b,1):min(a*b*(combineOp==4||combineOp==7?2:combineOp==5?4:1),1))*s.tint.a;
  if ((s.state.w&8)!=0) alpha*=.2;
  return clamp(alpha,0,1);
}
float materialAlpha(Surface s, vec2 uv, float vertex, bool sampled) {
  if ((s.state.w&1)!=0) return 1;
  float texel=sampled?textureLod(textures[nonuniformEXT(s.textureState.x)],uv*s.uv.xy+s.uv.zw,0).a:1;
  return blendModulation(s,uv,materialAlphaOf(s,texel,vertex));
}
vec4 materialColor(Surface s, vec4 texel, vec4 vertex) {
  vertex.rgb = linearColor(vertex.rgb);
  uint op = s.state.x;
  vec4 color = combineColor((op&3)|((op>>10)&4), arg((op>>2)&3,texel,vertex,s.factor), arg((op>>4)&3,texel,vertex,s.factor));
  vec4 alpha = combine(((op>>6)&3)|((op>>11)&4), arg((op>>8)&3,texel,vertex,s.factor), arg((op>>10)&3,texel,vertex,s.factor));
  vec4 result = vec4(color.rgb, alpha.a)*s.tint;
  result.rgb += s.pbrSurface.rgb;
  if ((s.state.w&8)!=0) result.a*=0.2; // Basic thin tinted-sheet approximation.
  if ((s.state.w&1)!=0) result.a=1;
  return clamp(result,0,1);
}
vec4 materialColor(Surface s, vec2 uv, vec4 vertex) {
  vec4 color = materialColor(s, albedoTexel(s, uv), vertex);
  color.a = blendModulation(s, uv, color.a);
  color.rgb *= colorModulation(s, uv);
  return color;
}
// The colour a surface reflects, what it emits (when `emissive`) and `self`,
// the part of its colour that emits instead of reflecting
// (remixapi_MaterialInfoSelfIlluminationEXT: material.x bit 5, the mask in
// bits 6-7, its scale in emission.w): colour = reflecting + self.
vec4 materialSurface(Surface s, vec2 uv, vec4 vertex, bool emissive, out vec3 emission, out vec3 self) {
  self = vec3(0);
  // A portal rim: coverage a, emitting a x C (a blended one C, which its
  // composition weighs by a).
  [[dont_flatten]] if (portalRimSurface(s)) {
    vec3 c;
    float a = portalRim(s, uv, vertex, c);
    emission = emissive ? c * s.emission.rgb * ((s.state.w&2u)!=0u ? 1. : a) : vec3(0);
    return vec4(0, 0, 0, a);
  }
  // A SolidEnergy surface: coverage a emitting G / a (its material's
  // emissive intensity is 0: not a light; G is what it adds where seen).
  [[dont_flatten]] if (solidEnergySurface(s)) {
    vec3 c;
    float a = solidEnergy(s, uv, c);
    emission = emissive ? c * ((s.state.w&2u)!=0u ? 1. : a) : vec3(0);
    return vec4(0, 0, 0, a);
  }
  vec4 texel = albedoTexel(s, uv);
  vec4 color = materialColor(s, texel, vertex);
  color.a = blendModulation(s, uv, color.a);
  vec3 second = colorModulation(s, uv);
  color.rgb *= second;
  self = vec3(0);
  if ((s.material.x&32u)==0) { emission = emissive ? materialEmission(s, uv) * second : vec3(0); return color; }
  uint mask = (s.material.x>>6)&3u;
  vec4 map = s.textureState.z==0 ? vec4(1) : materialTexel(s, s.textureState.z-1, uv);
  vec3 m = (mask==2u ? vec3(map.a) : map.rgb) * (mask==1u ? texel.a : 1.) * s.emission.w;
  emission = emissive ? s.emission.rgb*color.rgb*m : vec3(0);
  self = color.rgb*clamp((m.r+m.g+m.b)/3, 0, 1);
  color.rgb -= self;
  return color;
}
// The G-buffer keeps the whole colour and, in the emission's alpha, the share
// of it that is self-illuminated, negated (positive values are debug identities).
float selfShare(vec3 reflecting, vec3 self) {
  float whole = reflecting.r+reflecting.g+reflecting.b+self.r+self.g+self.b;
  return whole>0 ? clamp((self.r+self.g+self.b)/whole, 0, 1) : 0;
}
bool decalSurface(Surface s) { return (s.state.w&64u)!=0; }
bool coverageBlended(Surface s) { return (s.state.w&34u)==2u; }
// A blended draw is a layer only where it lets something through. Coverage
// within half an 8-bit step of one covers fully: vertex alpha interpolated
// from three 255s sums its barycentrics to just under one, which made every
// pixel of a sprite drawn at full alpha (ULTRAKILL's blood drops) a sheet.
bool blendedAtAlpha(Surface s,float a) { return (s.state.w&2u)!=0&&a<1-.5/255; }
// Additive blending (frame_tables.h state.x bit 14: destination factor ONE,
// source ONE or, bit 15, SRC_ALPHA; a host's glows, sparks and boost trails):
// the surface is light added over what is behind it, not matter. Wherever it
// is drawn (with SRC_ALPHA: where its coverage shows it, as any blended layer;
// visibleAlpha) it transmits everything and emits its colour, times its
// coverage with SRC_ALPHA: a
// blended hit of zero coverage, which no coverage layer is, and which the
// composition adds whole (pathtrace.comp additiveLayer). Shadow rays pass it.
bool additiveSurface(Surface s) { return (s.state.x&16384u)!=0u; }
void additiveHit(Surface s,inout vec4 color,inout vec3 emission,inout vec3 self) {
  if(!additiveSurface(s))return;
  emission+=(color.rgb+self)*((s.state.x&32768u)!=0u?color.a:1.);
  color=vec4(0);self=vec3(0);
}
bool alphaPass(Surface s, float a) {
  float ref=uintBitsToFloat(s.state.z); uint op=s.state.y;
  return op==7 || (op==1&&a<ref) || (op==2&&a==ref) || (op==3&&a<=ref) ||
    (op==4&&a>ref) || (op==5&&a!=ref) || (op==6&&a>=ref);
}

// Zero-coverage texels do not represent an interaction. A tinted sheet still
// transmits its color at zero opacity and must remain in the layer traversal.
bool visibleAlpha(Surface s,float a) {
  // An additive layer with source factor ONE shows at any coverage: alpha
  // takes no part in its blend (additiveSurface, state.x bit 15 clear).
  return alphaPass(s,a)&&(!coverageBlended(s)||a>0||(s.state.x&49152u)==16384u);
}
// Whether a surface shows its thin film: it has one, and films are on
// (frame.pathConfig.w bit 9 clear; iridescence.glsl).
// remixapi_MaterialOpenPbrEXT: the surface's OpenPBR parameters
// (frame_tables.h layerFields), read whole where a hit is made
// (pathtrace.comp surfaceHit), into the hit.
bool layered(Surface s) { return (s.layers0.x>>24)!=0u; }
Layers surfaceLayers(Surface s) {
  Layers l;
  l.specularColor=unpackUnorm4x8(s.layers0.x).rgb;
  vec2 specular=unpackHalf2x16(s.layers0.y);l.specularF0=specular.x;l.specularWeight=specular.y;
  vec4 coat=unpackUnorm4x8(s.layers0.z),tint=unpackUnorm4x8(s.layers0.w);
  l.coat=coat.x;l.coatRoughness=coat.y;l.coatColor=tint.rgb;l.coatDarkening=tint.a;
  l.coatIor=unpackHalf2x16(s.layers1.z).x;
  vec4 fuzz=unpackUnorm4x8(s.layers1.x),rest=unpackUnorm4x8(s.layers1.y);
  l.fuzzColor=fuzz.rgb;l.fuzz=fuzz.a;l.fuzzRoughness=rest.r;l.baseWeight=rest.g;l.anisotropy=rest.b;
  l.diffuseRoughness=coat.a;l.coatAnisotropy=rest.a;
  return l;
}
bool filmed(Surface s) { return s.film.x>0&&(frame.pathConfig.w&0x200u)==0u; }
// Subsurface scattering, unless the renderer turned it off (pathConfig.w 0x400,
// its kind 0x800 a profile, 0x1000 thin opaque).
bool subsurfaced(Surface s) { return s.subsurface.w>0&&(frame.pathConfig.w&(0x400u|(s.subsurfaceMaps.w==1u?0x800u:0x1000u)))==0u; }
