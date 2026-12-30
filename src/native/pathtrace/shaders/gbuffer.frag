#version 460
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "scene.glsl"
#include "relief.glsl"
#include "relief_shell.glsl"
#include "water_waves.glsl"
layout(push_constant) uniform Draw {
  mat4 model;
  vec2 jitter;
  uint surfaceIndex;
  uint stableDepth;
  vec4 reverseDepth;
  // The pass at the geometry's size (rtx.native.pathtrace.lightingScale;
  // x > 0): its texture footprint's scale and its size, for the frame's.
  vec4 geometry;
} draw;
layout(location=0) in vec3 interpolatedPosition;
layout(location=1) flat in vec3 normal;
layout(location=2) in vec2 uv;
layout(location=3) in vec4 color;
layout(location=4) in vec3 previousPosition;
layout(location=5) flat in float triangleIdentity;
layout(location=6) flat in vec3 tangent;
layout(location=7) flat in vec3 bitangent;
layout(location=8) in vec3 authoredNormal;
layout(location=9) flat in vec3 corner0;
layout(location=10) flat in vec3 corner1;
layout(location=11) flat in vec3 corner2;
layout(location=12) flat in vec3 cornerNormal0;
layout(location=13) flat in vec3 cornerNormal1;
layout(location=14) flat in vec3 cornerNormal2;
layout(location=15) in vec4 woundW;
layout(location=16) in vec3 woundH;
layout(location=17) flat in uint triangleIndex;
// The G-buffer's variants (recordPrimary): SOLID shades surfaces that discard
// nowhere, PREPASS writes the depth of those that may, TESTED then shades them
// where that depth is theirs. SOLID and TESTED test depth before they run.
#if defined(SOLID)||defined(TESTED)
layout(early_fragment_tests) in;
#endif
#ifdef STABLE_DEPTH
layout(location=0) out float outDepth;
#else
layout(location=0) out vec4 outPosition;
layout(location=1) out vec4 outNormal;
layout(location=2) out vec4 outAlbedo;
layout(location=3) out vec4 outPrevious;
layout(location=4) out vec4 outEmission;
layout(location=5) out vec4 outPbr;
// SCCR displacement's record (relief.glsl reliefPack; zero: not displaced).
layout(location=6) out uvec4 outRelief;
#endif
// The fragment's reverse depth as the world camera maps it (gl_FragCoord.z,
// except for a view model, whose depth test runs on its own scale; nearer than
// the near plane is clamped to it).
vec3 position;
float worldDepth() {
  // (Bit 2: the pass draws into a part of the depth range: recordPrimary.)
  if((draw.stableDepth&6u)==0u)return gl_FragCoord.z;
  return clamp(dot(draw.reverseDepth,vec4(position,1))/(frame.camera*vec4(position,1)).w,0,1);
}
#ifndef STABLE_DEPTH
// A pixel's world size at the hit (per output pixel, as the UV footprint).
float pixelWorld=0;
// A shell hit (relief_shell.glsl shellReframe) shades from the result
// triangle: its face normal and tangent basis (z its interpolated normal).
bool shellShaded=false;
vec3 shellFace=vec3(0);
mat3 shellBasis=mat3(1);
// For the shell debug views: the march (reason OFF without one) and the
// hit's barycentrics (x below zero: not displaced).
ShellResult shellDebug;
vec3 hitBary=vec3(-1);
#endif
#if !defined(STABLE_DEPTH)&&!defined(PREPASS)
// SCCR displacement on a primary (relief.glsl): moves meshUv to where the
// view ray meets the relief, and returns the G-buffer record (zero where the
// surface does not displace here). Where the surface has shell data the
// shell march runs first (layer 2); any outcome but a hit it can shade from
// falls back to layer 1 at the mesh hit.
uvec4 displace(Surface s,vec3 direction,inout vec2 meshUv) {
  uint first=triangleIndex*3u;
  vec2 m0=s.vertices.v[s.indices.i[first]].uv.xy;
  vec2 m1=s.vertices.v[s.indices.i[first+1u]].uv.xy;
  vec2 m2=s.vertices.v[s.indices.i[first+2u]].uv.xy;
  // Barycentrics of the hit, by least squares.
  vec3 e1=corner1-corner0,e2=corner2-corner0,d=position-corner0;
  float d00=dot(e1,e1),d01=dot(e1,e2),d11=dot(e2,e2),d20=dot(d,e1),d21=dot(d,e2),det=d00*d11-d01*d01;
  if(!(abs(det)>1e-20))return uvec4(0);
  vec2 bc=vec2(d11*d20-d01*d21,d00*d21-d01*d20)/det;
  hitBary=vec3(1-bc.x-bc.y,bc);
  if(shellSurface(s)) {
    vec3 face;
    mat3 basis;
    float uvScale;
    if(shellMarch(s,triangleIndex,hitBary,direction,uvGradX*s.uv.xy,uvGradY*s.uv.xy,length(direction),pixelWorld,
                  shellDebug)&&shellDebug.reason==shellHit&&shellReframe(s,shellDebug,normalize(-direction),face,basis,
                                                                          uvScale)) {
      vec2 moved=(shellDebug.uv-s.uv.zw)/s.uv.xy;
      if(!any(isnan(moved))&&!any(isinf(moved))) {
        meshUv=moved;
        uvGradX*=uvScale;
        uvGradY*=uvScale;
        shellShaded=true;
        shellFace=face;
        shellBasis=basis;
        // The march's t is the along-ray distance below the mesh hit.
        float offset=(frame.reliefConfig.x&reliefFlagDepthOffset)!=0u?shellDebug.distance:0.;
        return reliefPack(moved,shellDebug.triangle,draw.surfaceIndex,true,shellDebug.orientation<0,offset);
      }
    }
  }
  vec2 displaced;
  float offset;
  if(!reliefDisplace(s,corner0,corner1,corner2,m0,m1,m2,cornerNormal0,cornerNormal1,cornerNormal2,authoredNormal,
                     hitBary,normalize(-direction),meshUv,uvGradX,uvGradY,displaced,offset))
    return uvec4(0);
  meshUv=displaced;
  return reliefPack(displaced,triangleIndex,draw.surfaceIndex,false,false,offset);
}
#endif
#ifndef STABLE_DEPTH
// The shell debug views (19 Shell Edges, 20 Shell Steps, 21 Prisms Crossed,
// 22 Shell Result; relief_shell.glsl): dark red, displacement off; purple,
// shell tracing off; black, a surface that does not displace.
vec3 shellDebugView(Surface s,uint view) {
  if(!reliefOn())return vec3(.35,0,0);
  if(!(frame.reliefShell.x>0))return vec3(.3,0,.4);
  if(view!=19u)return shellDebugColor(view,shellDebug);
  if(hitBary.x<-.5)return vec3(0);
  return shellDebugEdges(s,triangleIndex,hitBary,corner0,corner1,corner2,2*pixelWorld);
}
#endif
void main() {
  // The interpolated position, put back on its triangle's plane (through
  // its first corner). The rasterizer's interpolation leaves it off the plane
  // by an error that grows with the distance from the origin and with how
  // nearly edge-on the triangle is seen: past the shadow rays' offset
  // (offsetRay), where the surface then shadowed itself (gm_area51_rc1: black
  // slivers along a wall seen at a grazing angle), and to either side of a
  // plane at a whole coordinate from one triangle to the next. A camera
  // ray's hit is rebuilt from the corners (pathtrace.comp) and lies on it.
  position=interpolatedPosition;
  {
    float area=dot(normal,normal);
    if(area>0)position-=normal*(dot(position-corner0,normal)/area);
  }
  Surface s=surfaces[draw.surfaceIndex];
  // Water: its moving mesh or the flat surface, not both (water_waves.glsl).
  if(waterSurface(s)&&!waterShowsAt(s,position))discard;
  // remixapi_InstanceInfoBackdropEXT (state.w bits 27-28): recordPrimary
  // draws the backdrop, then the portals' depth (BACKDROP_PORTAL), then the
  // world. A portal and the backdrop behind portals have no stable depth.
  uint backdrop=(s.state.w>>27)&3u;
#if defined(STABLE_DEPTH)
  if(backdrop>=2u)discard;
#elif !defined(BACKDROP_PORTAL)
  if(backdrop==3u)discard;
#endif
  // A CUT instance is not seen where its mask group covers. The G-buffer is
  // sampled at the jittered position; stable depth at the output pixel.
  if(frame.cutConfig.x!=0u&&(s.state.w&0x3f0000u)!=0u) {
#ifdef STABLE_DEPTH
    vec2 screen=gl_FragCoord.xy/vec2(textureSize(textures[nonuniformEXT(frame.cutConfig.x-1u)],0));
#else
    vec2 screen=(gl_FragCoord.xy+draw.jitter)/(draw.geometry.x>0?draw.geometry.yz:vec2(frame.target.xy));
#endif
    if(cutSurface(s.state.w,cutCoverage(screen)))discard;
  }
  // Match world-space ray facing independently of projection handedness.
  // The geometric normal includes mirrored instance transforms.
  vec4 projected=frame.camera*vec4(position,1);
  vec4 nearPoint=frame.inverseCamera*vec4(projected.xy/projected.w,0,1);
  vec3 direction=position-nearPoint.xyz/nearPoint.w;
#ifdef BACKDROP_PORTAL
  // Its front only, as camera rays cross it (pathtrace.comp queryScene): its
  // depth alone (the pipeline writes no colour), over the backdrop drawn
  // before it and in front of what the world then draws behind it.
  if(dot(normal,direction)<=0)discard;
  return;
#endif
#ifndef SOLID
  // (SOLID: gbuffer.vert did not send a back face here.)
  if((s.state.w&4)==0&&dot(normal,direction)<=0)discard;
#endif
  // A wound cut (remixapi_InstanceInfoWoundCutEXT): a half missing at any
  // vertex interpolates above zero there.
  woundTerm=0;
  if(s.textureState.y!=0u) {
    Surface r=surfaces[s.textureState.y];
    woundTerm=woundValue(r,woundW,uint(woundH.y>0)|uint(woundH.z>0)<<1);
    if(woundCut(r,woundTerm,woundH.x))discard;
  }
  // What the camera does not see of the instance (back faces, parts in
  // clusters outside its visible set), as cameraHit rejects them.
  if(frame.cameraCull.x!=0u) {
    float distance=length(direction);
    if(cameraCulled(s.state.w,dot(normal,direction)>0,nearPoint.xyz/nearPoint.w,direction/distance,distance))discard;
  }
  // Footprint per output pixel (visibilityProbe.z: render/output size).
  float footprint=draw.geometry.x>0?draw.geometry.x:frame.visibilityProbe.z;
  uvGradX=dFdx(uv)*footprint;
  uvGradY=dFdy(uv)*footprint;
#ifndef STABLE_DEPTH
  pixelWorld=max(length(dFdx(position)),length(dFdy(position)))*footprint;
  shellDebug.reason=shellOff;
  shellDebug.steps=shellDebug.crossings=0u;
#endif
#ifdef STABLE_DEPTH
  // Blended sheets do not occlude raster particles or coplanar feedback.
  if((s.state.w&2)!=0)discard;
  // Coverage only, as the G-buffer's alpha test: the texture's alpha, read
  // only where the test and the combiner use it (no colour, no emission).
  // Every opaque draw is shaded again here at output resolution.
  if(s.state.y!=7u) {
    float texel=(alphaOperands(s)&1u)!=0?materialTexel(s,s.textureState.x,uv).a:1;
    if(!visibleAlpha(s,materialAlphaOf(s,texel,color.a)))discard;
  }
  // A view model in the nearer half of the range, ordered within itself: a
  // game draws it over everything its world camera drew, its sprites among
  // them (a muzzle flash, drawn with the world's and before the weapon), so
  // the world's raster overlays do not show over it, wherever they are. An
  // overlay of the view model itself takes the same half (the raster
  // renderer's viewModelDepth) and is tested against its surfaces.
  outDepth=(draw.stableDepth&2u)!=0u?.5*(1-worldDepth()):1-worldDepth();
#else
  vec3 emission,self;
#ifdef PREPASS
  vec2 shadedUv=uv;
  uvec4 relief=uvec4(0);
  vec4 albedo=materialSurface(s,uv,color,true,emission,self);
  if(!visibleAlpha(s,albedo.a))discard;
#else
  // The material is read where the view ray meets the relief; coverage
  // (alpha tests and cutouts) stays at the mesh's UV, as the depth prepass
  // and traced rays see it.
  vec2 shadedUv=uv;
  uvec4 relief=reliefSurface(s)?displace(s,direction,shadedUv):uvec4(0);
  vec4 albedo=materialSurface(s,shadedUv,color,true,emission,self);
  if(reliefRecorded(relief)&&s.state.y!=7u)
    albedo.a=materialAlphaOf(s,(alphaOperands(s)&1u)!=0?materialTexel(s,s.textureState.x,uv).a:1,color.a);
  if(!visibleAlpha(s,albedo.a))discard;
#endif
#ifdef PREPASS
  // Depth alone: every discard above is the shading pass's own.
  outPosition=outNormal=outAlbedo=outPrevious=outEmission=outPbr=vec4(0);
  outRelief=uvec4(0);
  return;
#endif
  // An additive layer: zero coverage and its emission (scene.glsl additiveHit).
  // A coverage layer keeps at least one step of the 8-bit albedo's alpha, so
  // that zero read back means additive alone (pathtrace.comp additiveLayer).
  additiveHit(s,albedo,emission,self);
  // Foam on the water: an opaque white surface there (pathtrace.comp surfaceHit).
  float foamWhite;vec2 foamTilt;
  bool foam=waterSurface(s)&&waterFoam(s,position,length(direction),
    foamPoint(ivec2(gl_FragCoord.xy)+ivec2(frame.config.z%1021u*1931u,frame.config.z%509u*4057u)).x,foamWhite,foamTilt);
  if(foam){albedo=vec4(vec3(foamWhite),1);emission=self=vec3(0);}
  if(blendedAtAlpha(s,albedo.a)&&!additiveSurface(s)&&(s.state.w&32u)==0u)albedo.a=max(albedo.a,1./255);
  vec3 n=normalize(normal);
  if(dot(n,direction)>0)n=-n;
  // A shell hit's frame (displace); its position stays the mesh hit's.
  vec3 tangentIn=tangent,bitangentIn=bitangent,authored=authoredNormal;
  if(shellShaded) {
    n=shellFace;
    authored=shellBasis[2];
    tangentIn=shellBasis[0];
    bitangentIn=shellBasis[1];
  }
  uint view=frame.splitLocal.w;
  if(view>=19u&&view<=22u) {
    albedo.rgb=shellDebugView(s,view);
    self=vec3(0);
  }
  outPosition=vec4(position,1-worldDepth());
  outRelief=relief;
  // Zero is background, one opaque/cutout, two coverage, three a tinted sheet,
  // four a decal, five a measured sheet; plus 8 on a viewmodel, plus 16
  // for thin film, explicit metal colour, subsurface or OpenPBR data requiring retracing.
  // Plus 32 for a replacement screen, energy surface or ray portal.
  vec3 smoothNormal=shadingNormal(authored,n,normalize(-direction));
  vec3 t=tangentIn-smoothNormal*dot(smoothNormal,tangentIn);
  if(dot(t,t)<1e-12)t=cross(abs(smoothNormal.z)<.999?vec3(0,0,1):vec3(0,1,0),smoothNormal);
  t=normalize(t);
  vec3 b=cross(smoothNormal,t);
  if(dot(b,bitangentIn)<0)b=-b;
  bool measured=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
  // Wet from the waves on a beach: retraced too (pathtrace.comp wetGround).
  bool wet=frame.waterField!=0ul&&!waterSurface(s)&&!blendedAtAlpha(s,albedo.a)&&waterWet(position,n).x>0;
  outNormal=vec4(materialNormal(s,shadedUv,mat3(t,b,smoothNormal),normalize(-direction)),(decalSurface(s)?4:blendedAtAlpha(s,albedo.a)?(measured?5:(s.state.w&32)!=0?3:2):1)+((draw.stableDepth&2u)!=0u?8:0)+((filmed(s)||(s.material.x&256u)!=0u||subsurfaced(s)||layered(s)||wet)?16:0)+((s.state.w&0x3c07000u)!=0u?32:0));
  vec2 rm=materialParameters(s,shadedUv,albedo.rgb);
  bool pbr=s.pbr.z!=0;
  if(foam) {
    vec3 bumped=waterNormal(s,position,n,normalize(-direction));uint up=uint(frame.upAxis);
    bumped[up==0u?1:0]+=foamTilt.x;bumped[up==2u?1:2]+=foamTilt.y;
    outNormal=vec4(normalize(bumped),1);
    rm=vec2(.85,0);
  }
  outPbr=vec4(pbr?rm.x:-1,rm.y,encodeGeometricNormal(n));
  outAlbedo=vec4(albedo.rgb+self,albedo.a);
  // Shadow rays leave smooth-shaded triangles lifted, and light sampling
  // ends at their smooth horizon (terminatorLift): barycentrics of the
  // interpolated position, by least squares.
  float lift=0;vec3 horizon=n;
  if(frame.localProbeParams.w!=0&&!shellShaded) {
    vec3 e1=corner1-corner0,e2=corner2-corner0,d=position-corner0;
    float d00=dot(e1,e1),d01=dot(e1,e2),d11=dot(e2,e2),d20=dot(d,e1),d21=dot(d,e2),det=d00*d11-d01*d01;
    if(abs(det)>1e-20) {
      vec2 bc=clamp(vec2(d11*d20-d01*d21,d00*d21-d01*d20)/det,0.,1.);
      lift=terminatorLift(corner0,corner1,corner2,cornerNormal0,cornerNormal1,cornerNormal2,vec3(1-bc.x-bc.y,bc),n,
                          frame.localProbeParams.w,uintBitsToFloat(frame.visibilityConfig.w),horizon);
    }
  }
  outPrevious=vec4(previousPosition,packPreviousW(s.previousVertices!=0,lift,horizon,n));
  outEmission=vec4(emission,triangleIdentity>0?triangleIdentity:-selfShare(albedo.rgb,self));
#endif
}
