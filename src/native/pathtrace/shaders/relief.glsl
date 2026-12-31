// SCCR displacement, layer 1 (docs/features/sccr-displacement.md): relaxed
// cone stepping through a material's height field, with curvature
// correction, world-unit depth, step LOD and self-shadows.
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/shaders/rtx/concept/surface_material/pom_sccr.slangh and
// src/dxvk/shaders/rtx/concept/surface/surface_interaction_sccr.slangh
// (MIT; src/native/scene/LICENSE-sccr.txt).
//
// A march position is (uv, depth): uv in the sampled texture's coordinates
// (mesh UV * s.uv.xy + s.uv.zw), depth 0 at the top of the height field
// (white) and 1 at its bottom. A ray advances by vec3(dirUv, 1) per unit of
// depth. The field (scene/relief_maps.h) holds the height in R and, at mip 0,
// the square root of the relaxed cone ratio in G (0: no cone).
#ifndef RELIEF_GLSL
#define RELIEF_GLSL

// frame.reliefConfig.x.
const uint reliefFlagOn=1u,reliefFlagDepthOffset=2u,reliefFlagStableFrame=4u,reliefFlagDirectShadows=8u,
           reliefFlagIndirectShadows=16u,reliefFlagIndirectHits=32u,reliefFlagFoldGuard=64u,
           reliefFlagShellShadows=128u,reliefFlagConservativeCones=256u,reliefFlagPsr=512u,
           reliefFlagIgnoreCones=1024u;
// Surface.relief.x.
const uint reliefSlotMask=0xffffu,reliefConeBit=0x10000u,reliefShellBit=0x20000u;

bool reliefOn() { return (frame.reliefConfig.x&reliefFlagOn)!=0u; }
// Whether a surface displaces this frame.
bool reliefSurface(Surface s) { return reliefOn()&&(s.relief.x&reliefSlotMask)!=0u; }
uint reliefConeSteps() { return frame.reliefConfig.y&255u; }
uint reliefBinarySteps() { return (frame.reliefConfig.y>>8)&255u; }
uint reliefConeShadowSteps() { return (frame.reliefConfig.y>>16)&255u; }
uint reliefIndirectShadowSteps() { return frame.reliefConfig.y>>24; }
float reliefMaxIterations() { return float(max(frame.reliefConfig.z&0xffffu,1u)); }
// The material's depths below (in) and above (out) the mesh, in UV, with the
// displacement factors.
vec2 reliefDepths(Surface s) {
  return vec2(uintBitsToFloat(s.relief.y)*frame.reliefDepth.x,uintBitsToFloat(s.relief.z)*frame.reliefDepth.y);
}

// The field as a march reads it. A curve (curvature correction) offsets its
// depth by 0.5 d^T Q d with d = uv - origin, clamped to +-limit; limit 0
// leaves it flat. The offset's slope narrows the cone: c' = c / (1 + c |grad|).
struct ReliefField {
  uint slot;
  uint hex; // hex tiling (hex_tiling.glsl; 0: off): the cells' heights mixed as their colours are
  bool cones;
  float lod;
  vec2 origin;
  vec3 quadric; // (uu, uv, vv), in depth per UV^2
  float limit;
};
ReliefField reliefField(Surface s) {
  ReliefField f;
  f.slot=(s.relief.x&reliefSlotMask)-1u;
  f.hex=hexTiled(s)?s.relief.w:0u;
  f.cones=(s.relief.x&reliefConeBit)!=0u&&(frame.reliefConfig.x&reliefFlagIgnoreCones)==0u;
  f.lod=0;
  f.origin=vec2(0);
  f.quadric=vec3(0);
  f.limit=0;
  return f;
}
// (depth, cone ratio in UV per unit of depth, 0 when unknown).
vec2 reliefSample(ReliefField f,vec2 uv) {
  vec2 hc;
  [[dont_flatten]] if(f.hex!=0u) {
    HexCells h=hexCells(f.hex,uv);
    vec3 heights=vec3(0);
    [[dont_unroll]] for(int i=0;i<3;++i)if(h.weight[i]>0) {
      hc=textureLod(textures[nonuniformEXT(f.slot)],hexCell(f.hex,h,uv,i).uv,f.lod).rg;
      heights[i]=hc.x;
    }
    float influence=hexHeights(f.hex);
    if(influence>0)h.weight=hexHigher(h.weight,heights,influence);
    // A cone holds within its cell: no step reaches past where another shows.
    hc=vec2(dot(h.weight,heights),h.margin>0?min(hc.y,sqrt(h.margin)):0);
  } else hc=textureLod(textures[nonuniformEXT(f.slot)],uv,f.lod).rg;
  vec2 dc=vec2(1-hc.x,f.cones?hc.y*hc.y:0);
  if(f.limit<=0)return dc;
  vec2 d=uv-f.origin;
  vec2 g=vec2(f.quadric.x*d.x+f.quadric.y*d.y,f.quadric.y*d.x+f.quadric.z*d.y);
  float offset=.5*dot(d,g),clamped=clamp(offset,-f.limit,f.limit);
  if(dc.y>0&&clamped==offset)dc.y=dc.y/(1+dc.y*length(g));
  return vec2(dc.x-clamped,dc.y);
}
float reliefTexelUv(ReliefField f) {
  ivec2 size=textureSize(textures[nonuniformEXT(f.slot)],0);
  return 1./float(max(max(size.x,size.y),1));
}

// Marches from start (start.z < maxDepth) to the first crossing of the field
// in at most maxSteps steps, none past maxDepth. The first coneSteps steps
// are relaxed cone steps (GPU Gems 3, ch. 18) where the cone is known, never
// shorter than minStep; the rest are linear steps of minStep. The crossing
// is refined over the last step by at most binarySteps steps: bisections, a
// false-position step, then a final secant. refinePrecision (in depth, 0 for
// none) ends the bisections early, without the false-position step. crossed
// is false when the march reached maxDepth or ran out of steps.
vec3 reliefMarch(ReliefField f,vec3 start,vec2 dirUv,float minStep,uint coneSteps,uint maxSteps,uint binarySteps,
                 float refinePrecision,float maxDepth,out bool crossed,inout uint iterations) {
  float rayRatio=length(dirUv);
  vec3 position=start,previous=start;
  float gap=0,previousGap=0;
  bool hasPrevious=false;
  crossed=false;
  for(uint i=0u;i<maxSteps;++i) {
    vec2 dc=reliefSample(f,position.xy);
    gap=dc.x-position.z;
    if(gap<=0) { crossed=true; break; }
    if(position.z>=maxDepth)break;
    float advance=minStep;
    if(i<coneSteps&&dc.y>0)advance=max(dc.y*gap/(rayRatio+dc.y),minStep);
    advance=min(advance,maxDepth-position.z);
    previous=position;
    previousGap=gap;
    hasPrevious=true;
    position+=vec3(dirUv,1)*advance;
    ++iterations;
  }
  if(!crossed||!hasPrevious)return position;
  vec3 above=previous,below=position;
  float aboveGap=previousGap,belowGap=gap;
  uint bisections=binarySteps>0u?binarySteps-1u:0u;
  bool falsePosition=binarySteps>0u;
  if(refinePrecision>0) {
    float bracket=below.z-above.z;
    uint needed=bracket>refinePrecision?uint(ceil(log2(bracket/refinePrecision))):0u;
    if(needed<=bisections) { bisections=needed; falsePosition=false; }
  }
  for(uint j=0u;j<bisections;++j) {
    vec3 middle=.5*(above+below);
    float middleGap=reliefSample(f,middle.xy).x-middle.z;
    if(middleGap>0) { above=middle; aboveGap=middleGap; }
    else { below=middle; belowGap=middleGap; }
  }
  iterations+=bisections;
  if(falsePosition) {
    vec3 secant=mix(above,below,clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.));
    float secantGap=reliefSample(f,secant.xy).x-secant.z;
    if(secantGap>0) { above=secant; aboveGap=secantGap; }
    else { below=secant; belowGap=secantGap; }
    ++iterations;
  }
  return mix(above,below,clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.));
}

// The self-shadow march: the light ray from start (depth 0) down to the
// texel at texelDepth, in reliefMarch's steps. Returns
// clamp(1.5 - (texelDepth - hit) / minStep) for the first crossing, 1
// without one. It returns early once the crossing's bracket lies wholly in
// the 0 or the 1 range, with the value full refinement gives.
float reliefMarchVisibility(ReliefField f,vec3 start,vec2 dirUv,float minStep,uint coneSteps,uint maxSteps,
                            uint binarySteps,float refinePrecision,float texelDepth,inout uint iterations) {
  float occludedDepth=texelDepth-1.5*minStep,litDepth=texelDepth-.5*minStep;
  float rayRatio=length(dirUv);
  vec3 position=start,above=start;
  float gap=1,aboveGap=0;
  bool hasPrevious=false;
  for(uint i=0u;i<maxSteps;++i) {
    if(position.z>=texelDepth)return 1;
    vec2 dc=reliefSample(f,position.xy);
    gap=dc.x-position.z;
    if(gap<=0)break;
    float advance=minStep;
    if(i<coneSteps&&dc.y>0)advance=max(dc.y*gap/(rayRatio+dc.y),minStep);
    float remaining=texelDepth-position.z;
    above=position;
    aboveGap=gap;
    hasPrevious=true;
    position+=vec3(dirUv,1)*min(advance,remaining);
    // The last step lands exactly on the texel, whatever the rounding.
    if(advance>=remaining)position.z=texelDepth;
    ++iterations;
  }
  if(gap>0)return 1;
  if(!hasPrevious)return clamp(1.5-(texelDepth-position.z)/minStep,0.,1.);
  vec3 below=position;
  float belowGap=gap;
  if(below.z<=occludedDepth)return 0;
  if(above.z>=litDepth)return 1;
  uint bisections=binarySteps>0u?binarySteps-1u:0u;
  bool falsePosition=binarySteps>0u;
  if(refinePrecision>0) {
    float bracket=below.z-above.z;
    uint needed=bracket>refinePrecision?uint(ceil(log2(bracket/refinePrecision))):0u;
    if(needed<=bisections) { bisections=needed; falsePosition=false; }
  }
  for(uint j=0u;j<bisections;++j) {
    vec3 middle=.5*(above+below);
    float middleGap=reliefSample(f,middle.xy).x-middle.z;
    ++iterations;
    if(middleGap>0) {
      above=middle; aboveGap=middleGap;
      if(above.z>=litDepth)return 1;
    } else {
      below=middle; belowGap=middleGap;
      if(below.z<=occludedDepth)return 0;
    }
  }
  if(falsePosition) {
    vec3 secant=mix(above,below,clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.));
    float secantGap=reliefSample(f,secant.xy).x-secant.z;
    ++iterations;
    if(secantGap>0) { above=secant; aboveGap=secantGap; }
    else { below=secant; belowGap=secantGap; }
  }
  vec3 hit=mix(above,below,clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.));
  return clamp(1.5-(texelDepth-hit.z)/minStep,0.,1.);
}

// Step LOD (frame.reliefParams.x, 0 off): a march resolves only its
// footprint (a pixel's UV extent for the view ray, a texel's for shadows).
// minStep never goes below one footprint of travel, refinement stops at half
// a footprint, and a march covering under a quarter footprint takes one
// sample. parallaxUv is the UV distance the whole march covers.
struct ReliefStepLod {
  bool skip;
  float minStep, refinePrecision;
};
ReliefStepLod reliefFootprintLod(float parallaxUv,float footprintUv,float maxDepth,float minStep,float scale) {
  ReliefStepLod lod;
  lod.skip=false;
  lod.minStep=minStep;
  lod.refinePrecision=0;
  if(scale<=0||footprintUv<=0)return lod;
  float footprints=parallaxUv*scale/footprintUv;
  if(footprints<.25) { lod.skip=true; return lod; }
  float footprintDepth=maxDepth/footprints;
  lod.minStep=min(max(minStep,footprintDepth),maxDepth);
  lod.refinePrecision=.5*footprintDepth;
  return lod;
}
ReliefStepLod reliefStepLod(float parallaxUv,float footprintUv,float maxDepth,float minStep) {
  return reliefFootprintLod(parallaxUv,footprintUv,maxDepth,minStep,frame.reliefParams.x);
}
// More samples at oblique angles: from most iterations (grazing) to a quarter.
float reliefSamples(vec3 direction) {
  float most=reliefMaxIterations();
  return mix(most,most*.25,abs(direction.z));
}

// World-unit depth: the factor on a material's UV depth that gives it the
// world depth it has at referenceWorldUnitsPerUv (1 when the density is
// unknown; reliefDepth.w is 1 with world-unit depth off).
float reliefDepthScale(float uvToWorld) {
  if(frame.reliefDepth.z<=0||!(uvToWorld>0))return 1;
  float most=max(frame.reliefDepth.w,1.);
  return clamp(frame.reliefDepth.z/uvToWorld,1/most,most);
}

// What the march needs from the triangle at a hit, all in the sampled
// texture's UV: uvToWorld (the larger of |dP/du|, |dP/dv|), and the smooth
// base surface the vertex normals describe, a half-strength Phong patch
// (Boubekeur and Alexa 2008) whose height above the flat triangle around the
// hit is h(uv0 + d) = h0 + dot(g, d) + 0.5 d^T H d: baseLinear (h0, g,
// bound = max |c_ij| / 3) and baseQuadric (Huu, Huv, Hvv). The frame's
// tangents are dP/du and dP/dv divided by uvToWorld.
struct ReliefBase {
  float uvToWorld;
  vec4 baseLinear;
  vec3 baseQuadric;
  vec3 tangent, bitangent;
};
// (c01, c02, c12, bound) of the patch from world positions and unit world
// vertex normals on the side of triangleNormal; 0 with the curvature
// correction off or for normals that are not finite.
vec4 reliefEdgeCurvature(vec3 p0,vec3 p1,vec3 p2,vec3 n0,vec3 n1,vec3 n2,vec3 triangleNormal) {
  if(frame.reliefParams.y<=0)return vec4(0);
  float t0=dot(n0,triangleNormal),t1=dot(n1,triangleNormal),t2=dot(n2,triangleNormal);
  vec3 e01=p1-p0,e02=p2-p0,e12=p2-p1;
  float c01=.5*(dot(e01,n0)*t0-dot(e01,n1)*t1);
  float c02=.5*(dot(e02,n0)*t0-dot(e02,n2)*t2);
  float c12=.5*(dot(e12,n1)*t1-dot(e12,n2)*t2);
  vec4 r=vec4(c01,c02,c12,max(max(abs(c01),abs(c02)),abs(c12))/3);
  return any(isnan(r))||any(isinf(r))?vec4(0):r;
}
// From the corners' positions, sampled UVs and barycentrics of the hit.
// Returns false for degenerate UVs (the triangle then does not displace).
bool reliefBase(vec3 p0,vec3 p1,vec3 p2,vec2 t0,vec2 t1,vec2 t2,vec3 bary,vec4 edgeCurvature,out ReliefBase base) {
  base.uvToWorld=0;
  base.baseLinear=vec4(0);
  base.baseQuadric=vec3(0);
  base.tangent=base.bitangent=vec3(0);
  vec2 duv1=t1-t0,duv2=t2-t0;
  float determinant=duv1.x*duv2.y-duv2.x*duv1.y;
  if(!(abs(determinant)>=1e-8))return false;
  float inverseDeterminant=1/determinant;
  vec3 dp1=p1-p0,dp2=p2-p0;
  vec3 dpdu=(duv2.y*dp1-duv1.y*dp2)*inverseDeterminant;
  vec3 dpdv=(duv1.x*dp2-duv2.x*dp1)*inverseDeterminant;
  float uvToWorld=sqrt(max(dot(dpdu,dpdu),dot(dpdv,dpdv)));
  if(!(uvToWorld>0)||isinf(uvToWorld))return false;
  base.uvToWorld=uvToWorld;
  base.tangent=dpdu/uvToWorld;
  base.bitangent=dpdv/uvToWorld;
  if(!(edgeCurvature.w>0))return true;
  vec2 m1=vec2(duv2.y,-duv2.x)*inverseDeterminant,m2=vec2(-duv1.y,duv1.x)*inverseDeterminant,m0=-(m1+m2);
  float c01=edgeCurvature.x,c02=edgeCurvature.y,c12=edgeCurvature.z;
  float h0=-(bary.x*bary.y*c01+bary.x*bary.z*c02+bary.y*bary.z*c12);
  vec2 g=-(m0*(c01*bary.y+c02*bary.z)+m1*(c01*bary.x+c12*bary.z)+m2*(c02*bary.x+c12*bary.y));
  float huu=-2*(c01*m0.x*m1.x+c02*m0.x*m2.x+c12*m1.x*m2.x);
  float hvv=-2*(c01*m0.y*m1.y+c02*m0.y*m2.y+c12*m1.y*m2.y);
  float huv=-(c01*(m0.x*m1.y+m1.x*m0.y)+c02*(m0.x*m2.y+m2.x*m0.y)+c12*(m1.x*m2.y+m2.x*m1.y));
  vec4 linear=vec4(h0,g,edgeCurvature.w);
  vec3 quadric=vec3(huu,huv,hvv);
  if(!any(isnan(linear))&&!any(isinf(linear))&&!any(isnan(quadric))&&!any(isinf(quadric))) {
    base.baseLinear=linear;
    base.baseQuadric=quadric;
  }
  return true;
}
// The triangle's normal from the frame's tangents, on the side of `facing`.
vec3 reliefTriangleNormal(ReliefBase base,vec3 facing) {
  vec3 n=cross(base.tangent,base.bitangent);
  float l=length(n);
  if(!(l>1e-6))return facing;
  n/=l;
  return dot(n,facing)<0?-n:n;
}

// The view ray of a hit as a march (sccrPrimaryRay): start, UV per unit of
// march depth, its field's base curve, and the map from march depth tau back
// to the flat triangle's depth t = (tau - alpha) / beta, whose mesh point is
// t = meshDepth. worldPerDepth is the world size of one unit of t along the
// frame's normal. viewDir is the unit direction toward the viewer in the
// parallax frame (tangent, bitangent, normal). Returns false when the
// material does not displace.
struct ReliefRay {
  vec3 start;
  vec2 dirUv;
  ReliefField field;
  float alpha, beta, meshDepth, worldPerDepth;
};
bool reliefPrimaryRay(Surface s,ReliefBase base,vec2 uv,vec3 viewDir,out ReliefRay ray) {
  ray.field=reliefField(s);
  ray.field.origin=uv;
  ray.alpha=0;
  ray.beta=1;
  ray.meshDepth=0;
  ray.worldPerDepth=0;
  vec2 depths=reliefDepths(s);
  float total=depths.x+depths.y,scale=reliefDepthScale(base.uvToWorld);
  ray.dirUv=-viewDir.xy/max(viewDir.z,1e-4)*(total*scale);
  // The mesh lies (1 - neutral) units of depth below the top of the field;
  // frame.reliefParams.z >= 0 overrides the material's split.
  float neutral=frame.reliefParams.z>=0?frame.reliefParams.z:(total>0?depths.x/total:1);
  ray.meshDepth=1-neutral;
  ray.start=vec3(uv-ray.dirUv*ray.meshDepth,0);
  if(!(total>0))return false;
  float worldPerDepth=total*scale*base.uvToWorld;
  ray.worldPerDepth=worldPerDepth;
  float bound=base.baseLinear.w;
  if(frame.reliefParams.y<=0||!(worldPerDepth>0)||!(bound>0))return true;
  // The base moves the relief by at most half its depth and bends the ray's
  // depth rate by a factor in [0.5, 2].
  float sigma=min(frame.reliefParams.y/worldPerDepth,.5/bound);
  float beta=clamp(1+sigma*dot(base.baseLinear.yz,ray.dirUv),.5,2.);
  float alpha=sigma*base.baseLinear.x-(beta-1)*ray.meshDepth;
  ray.alpha=alpha;
  ray.beta=beta;
  ray.field.quadric=sigma*base.baseQuadric;
  ray.field.limit=min(1.,2*sigma*bound);
  // Where the base is concave the quadratic term can lift the field above
  // depth 0, so the march starts that much higher.
  vec3 q=ray.field.quadric;
  bool fallsAway=q.x<=0&&q.z<=0&&q.x*q.z>=q.y*q.y;
  float startDepth=fallsAway?0:-ray.field.limit;
  ray.start=vec3(uv+ray.dirUv*((startDepth-alpha)/beta-ray.meshDepth),startDepth);
  ray.dirUv/=beta;
  return true;
}
// A pixel's UV extent along dirUv from the footprint axes gx, gy (per output
// pixel); 0 without either.
float reliefViewFootprint(vec2 gx,vec2 gy,vec2 dirUv) {
  float l=length(dirUv);
  if(l<=0)return 0;
  vec2 d=dirUv/l;
  return length(vec2(dot(gx,d),dot(gy,d)));
}
// The Cone Error debug view's reference: the view march in linear steps of
// 1/256 of the depth, without cones or step LOD.
bool reliefLinearReference=false;
// The view march: (uv, march depth) of the first crossing.
vec3 reliefTrace(ReliefRay ray,vec2 uv,vec2 gx,vec2 gy,vec3 viewDir,inout uint iterations) {
  float samples=reliefSamples(viewDir);
  // 1 unless the curvature correction starts the march above the field.
  float marchDepth=1-ray.start.z;
  ReliefStepLod lod=reliefStepLod(length(ray.dirUv)*marchDepth,reliefViewFootprint(gx,gy,ray.dirUv),marchDepth,
                                  1/samples);
  uint coneSteps=reliefConeSteps();
  if(reliefLinearReference) {
    lod.skip=false;
    lod.minStep=1./256;
    lod.refinePrecision=0;
    ray.field.cones=false;
    coneSteps=0u;
  }
  if(lod.skip) {
    // Less than a fraction of a pixel: the depth at the mesh's UV places it.
    iterations=1u;
    return ray.start+vec3(ray.dirUv,1)*(reliefSample(ray.field,uv).x-ray.start.z);
  }
  bool crossed;
  return reliefMarch(ray.field,ray.start,ray.dirUv,lod.minStep,coneSteps,
                     coneSteps+uint(ceil(marchDepth/lod.minStep))+1u,reliefBinarySteps(),lod.refinePrecision,1,
                     crossed,iterations);
}
// Depth offset: the along-ray world distance from the mesh point to the
// relief point at march depth hitDepth (positive below the mesh).
// viewDirFrameLength is the view direction's length in the frame before
// normalising (the frame's tangents are not unit length).
float reliefDepthOffset(ReliefRay ray,vec3 viewDir,float viewDirFrameLength,float hitDepth) {
  if(!(ray.worldPerDepth>0))return 0;
  float meshRelative=(hitDepth-ray.alpha)/ray.beta-ray.meshDepth;
  float offset=meshRelative*ray.worldPerDepth/(max(viewDir.z,1e-4)*viewDirFrameLength);
  return isnan(offset)||isinf(offset)?0:offset;
}

// The view march of a hit (layer 1): where the ray toward the hit from
// `viewer` (unit, toward the eye) meets the relief. p0..p2 are the
// triangle's world corners, m0..m2 their mesh UVs, n0..n2 their world vertex
// normals (any side; not finite: no curvature correction), smoothNormal the
// interpolated normal (zero: the triangle's), bary the hit's barycentrics,
// meshUv its mesh UV and gx, gy the footprint in mesh UV. Returns false where
// the surface does not displace; otherwise the displaced mesh UV and the
// depth offset (zero with that option off).
bool reliefDisplace(Surface s,vec3 p0,vec3 p1,vec3 p2,vec2 m0,vec2 m1,vec2 m2,vec3 n0,vec3 n1,vec3 n2,vec3 smoothNormal,
                    vec3 bary,vec3 viewer,vec2 meshUv,vec2 gx,vec2 gy,out vec2 displaced,out float depthOffset) {
  displaced=meshUv;
  depthOffset=0;
  if(s.uv.x==0||s.uv.y==0)return false;
  vec3 triangleNormal=cross(p1-p0,p2-p0);
  float area=length(triangleNormal);
  if(!(area>0))return false;
  triangleNormal/=area;
  if(dot(triangleNormal,viewer)<0)triangleNormal=-triangleNormal;
  // Vertex normals on the triangle normal's side.
  float side=dot(n0+n1+n2,triangleNormal)<0?-1.:1.;
  vec4 curvature=reliefEdgeCurvature(p0,p1,p2,n0*side,n1*side,n2*side,triangleNormal);
  ReliefBase base;
  if(!reliefBase(p0,p1,p2,m0*s.uv.xy+s.uv.zw,m1*s.uv.xy+s.uv.zw,m2*s.uv.xy+s.uv.zw,bary,curvature,base))return false;
  // The parallax frame: the UV tangents with the interpolated normal, or
  // the triangle's (stable frame: the relief moves rigidly with it).
  vec3 frameNormal=triangleNormal;
  if((frame.reliefConfig.x&reliefFlagStableFrame)==0u&&dot(smoothNormal,smoothNormal)>1e-12) {
    frameNormal=normalize(smoothNormal);
    if(dot(frameNormal,viewer)<0)frameNormal=-frameNormal;
  }
  vec3 viewFrame=inverse(mat3(base.tangent,base.bitangent,frameNormal))*viewer;
  float frameLength=length(viewFrame);
  if(!(frameLength>0))return false;
  vec3 viewDir=viewFrame/frameLength;
  vec2 uv=meshUv*s.uv.xy+s.uv.zw;
  ReliefRay ray;
  if(!reliefPrimaryRay(s,base,uv,viewDir,ray))return false;
  uint iterations=0u;
  vec3 hit=reliefTrace(ray,uv,gx*s.uv.xy,gy*s.uv.xy,viewDir,iterations);
  vec2 moved=(hit.xy-s.uv.zw)/s.uv.xy;
  if(any(isnan(moved))||any(isinf(moved)))return false;
  displaced=moved;
  if((frame.reliefConfig.x&reliefFlagDepthOffset)!=0u)depthOffset=reliefDepthOffset(ray,viewDir,frameLength,hit.z);
  return true;
}

// Self-shadow toward rayDirection (unit, in the parallax frame) of the texel
// at uv (sampled UV). depthScale is the primary march's world-unit depth
// scale. footprintUv >= 0 asks for a coarse indirect-light query (that
// footprint in UV, or 0 when unknown); reliefFullShadow for full detail.
const float reliefFullShadow=-1.;
float reliefVisibility(Surface s,vec2 uv,vec3 rayDirection,float depthScale,float footprintUv) {
  vec2 depths=reliefDepths(s);
  float total=(depths.x+depths.y)*depthScale;
  if(total<=0)return 1;
  vec2 dirUv=-rayDirection.xy/max(rayDirection.z,1e-4)*total;
  ReliefField f=reliefField(s);
  float texelUv=reliefTexelUv(f),parallaxUv=length(dirUv);
  // Coarse: the footprint, at least 1/N of the light ray's parallax, read at
  // the mip whose texel is half of it, without cones (they bound mip 0).
  bool coarse=footprintUv>=0&&reliefIndirectShadowSteps()>0u;
  float footprint=texelUv;
  if(coarse) {
    footprint=max(max(footprintUv,parallaxUv/float(reliefIndirectShadowSteps())),texelUv);
    f.lod=max(log2(footprint/texelUv)-1,0.);
    f.cones=f.cones&&f.lod<=0;
  }
  float texelDepth=reliefSample(f,uv).x;
  if(texelDepth<=0)return 1;
  float samples=reliefSamples(rayDirection);
  ReliefStepLod lod=coarse?reliefFootprintLod(parallaxUv*texelDepth,footprint,texelDepth,1/samples,1)
                          :reliefStepLod(parallaxUv*texelDepth,texelUv,texelDepth,1/samples);
  if(lod.skip)return 1;
  float refinePrecision=lod.refinePrecision>0?.125*lod.minStep:0;
  uint iterations=0u;
  return reliefMarchVisibility(f,vec3(uv-dirUv*texelDepth,0),dirUv,lod.minStep,reliefConeShadowSteps(),
                               reliefConeShadowSteps()+uint(ceil(texelDepth/lod.minStep))+1u,
                               coarse?0u:reliefBinarySteps(),refinePrecision,texelDepth,iterations);
}

// The G-buffer record (primaryRelief, RGBA32UI; all zero: not displaced):
// x, y the displaced mesh UV's float bits; z the triangle (bits 0-23, in the
// surface's own index order) | bit 24 shell pixel | bit 25 shell orientation
// -1 | bits 26-31 bits 16-21 of surface + 1; w bits 0-15 of surface + 1 |
// half(depth offset) << 16. A triangle >= 2^24 or surface + 1 >= 2^22 writes
// zero. A C++ twin is in tests/pathtrace/relief_march.cpp.
uvec4 reliefPack(vec2 uv,uint triangle,uint surface,bool shell,bool flipped,float depthOffset) {
  uint id=surface+1u;
  if(triangle>=0x1000000u||id>=0x400000u)return uvec4(0);
  return uvec4(floatBitsToUint(uv.x),floatBitsToUint(uv.y),
               triangle|(shell?1u<<24:0u)|(flipped?1u<<25:0u)|(id>>16)<<26,
               (id&0xffffu)|packHalf2x16(vec2(depthOffset,0))<<16);
}
bool reliefRecorded(uvec4 r) { return r!=uvec4(0); }
// How far the depth and motion guides move along a view ray of length t for
// a depth offset: to t + offset, never nearer than t / 2.
float reliefGuideShift(float t,float offset) { return max(t+offset,.5*t)-t; }
uint reliefTriangle(uvec4 r) { return r.z&0xffffffu; }
// The surface index, or ~0u without a record.
uint reliefRecordSurface(uvec4 r) { return ((r.z>>26)<<16|(r.w&0xffffu))-1u; }
bool reliefShellPixel(uvec4 r) { return (r.z&(1u<<24))!=0u; }
float reliefShellOrientation(uvec4 r) { return (r.z&(1u<<25))!=0u?-1.:1.; }
float reliefRecordDepthOffset(uvec4 r) { return unpackHalf2x16(r.w>>16).x; }
#endif
