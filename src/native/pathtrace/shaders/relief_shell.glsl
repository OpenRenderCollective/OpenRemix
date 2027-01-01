// SCCR displacement, layer 2 (docs/features/sccr-displacement.md): the
// march of a displaced primary hit through prisms between a static mesh and
// an inner copy of it, so deep relief stays attached to the mesh across
// triangle edges; and the self-shadows of the pixels it marched.
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/shaders/rtx/concept/surface_material/sccr_shell_march.slangh and
// src/dxvk/shaders/rtx/pass/sccr_shell/sccr_shell.slangh (MIT;
// src/native/scene/LICENSE-sccr.txt). A CPU copy is in
// tests/pathtrace/relief_shell_march.cpp: keep them in step.
//
// The volume: the mesh is the outer shell. Each vertex i has a shell vector
// s_i, its welded direction (scene/relief_shell.h) times the world depth D in
// object units there, and the inner shell lies at p_i - s_i. A prism point at
// barycentrics (b0, b1, b2) and depth fraction h in [0, 1] is
// X = sum_i b_i (p_i - h s_i); prism coordinates are x = (b1, b2, h). Edge
// slot e is the side opposite vertex e. The march runs in object space with
// the ray direction not renormalised, so t stays the along-ray world distance
// from the mesh hit; each step solves X(x) = P(t) by Newton and compares the
// field's depth at the prism's UV with h. D is the material's depth times
// referenceWorldUnitsPerUv (shell tracing forces world-unit depth and the zero
// plane at the top, so layer 1 agrees at the hand-off); the fold guard caps
// it per welded vertex where a triangle would fold. With
// rtx.displacement.shell.followWorldUnitDepth D is instead the depth layer 1
// gives the entry triangle, by its own texture density; one D holds for a
// whole march.
//
// Data: Surface.shell, read by device address. Triangles and vertices are the
// surface's own (Surface.indices, the order the G-buffer record uses).
#ifndef RELIEF_SHELL_GLSL
#define RELIEF_SHELL_GLSL

layout(buffer_reference, std430, buffer_reference_align=4) readonly buffer ShellWords { uint w[]; };

// scene/relief_shell.h.
const uint shellHeaderDwords=4u,shellVersion=4u,shellNeighbourMask=0x3fffffffu,shellNeighbourNonManifold=0x3fffffffu,
           shellNeighbourFlipped=0x7fffffffu,shellNeighbourDegenerate=0xbfffffffu,shellVertexDegenerate=1u<<17,
           shellVertexUnwelded=1u<<18;
bool shellBoundary(uint word) { return (word&shellNeighbourMask)==shellNeighbourMask; }

// Why a march returned (ShellResult.reason), also the Shell Result debug
// view's colours. shellMarch returns false for these, and layer 1 runs:
// OFF (shell tracing off or the material does not displace), NO_DATA,
// DISTANCE (beyond maxDistance, D under minDepthPixels, a flat-skipped entry
// triangle or one past the distortion limit), FAILED (the entry prism
// is degenerate or the ray does not enter the shell). It returns true for
// HIT, BOUNDARY (left through a boundary side) and OUTER (left through the
// mesh, or ran out while rising above the field), and false again for LIMIT
// (ran out of steps or prisms going down) and SOLVE (an inverted prism or no
// convergence). Only HIT is shaded from the march; exits shade layer 1.
const uint shellOff=0u,shellNoData=1u,shellDistance=2u,shellFailed=3u,shellHit=4u,shellBoundaryExit=5u,shellOuter=6u,
           shellLimit=7u,shellNoSolve=8u;
// Prism faces besides edge slots 0-2.
const uint shellFaceTop=3u,shellFaceBottom=4u,shellFaceNone=5u;
const float shellBaryEpsilon=1e-4,shellDepthEpsilon=1e-4;
// A result more than 60 degrees from the hit's face is not shaded from the
// march (shellReframe): its light rays would start behind the hit face.
const float shellReframeMinCos=.5;
// Cone steps are divided by this, since depth and UV rates change in a step.
const float shellConeSafety=1.25;
const uint shellNewtonIterations=3u;
const float shellNewtonTolerance=1e-5,shellNewtonAccept=1e-3;
// A prism is degenerate where the shell vector lies within this cosine of
// the triangle's plane, inverted on the other side.
const float shellMinCosine=1e-3;
// Steps are at most this fraction of the prism's shortest edge.
const float shellMaxStepEdges=.5;
// Linear steps take the depth rate as at least this many units of h per D.
const float shellMinRate=.05;
const float shellExitOvershoot=1e-3,shellExitNudge=1e-5;
const uint shellStepsPerCrossing=4u;
// A crossing straight from a step keeps that step's field sample when both
// triangles' UVs agree there within this fraction of the new UV extent.
const float shellUvContinuity=2e-3;
// A march out of steps while rising is carried on straight to the top only
// within this many prism sizes: the prisms bend, so a longer line could end
// under the mesh.
const float shellMaxTopExtrapolation=.5;
// The relief's fade at borders (shellFieldDepth): the middle of a side that
// joins two corners on the border counts as this share of its length away
// from it (the diagonal of a square lies that far from its sides); the share
// of the relief changes by at most this much per width of the fade.
const float shellFadeSide=.35,shellFadeRate=1.5,shellFadeMost=4096;
const uint shellNoFade=0xffffffffu;
// A flat-skipped pixel's relief point counts as inside the entry triangle
// within this much in barycentrics.
const float shellCarvedInsideTolerance=1e-3;
// The kinds of boundary exit: an open edge, a neighbour that does not load,
// non-manifold, flipped winding, a degenerate direction.
const uint shellBoundaryOpen=0u,shellBoundaryBlocked=1u,shellBoundaryNonManifold=2u,shellBoundaryFlipped=3u,
           shellBoundaryDegenerate=4u;
// A shell pixel's scene shadow ray starts this far (x D) off the mesh where
// the shadow march left it.
const float shellShadowExitOffset=1e-3;
// Below this fraction of a footprint a march takes one sample (as layer 1).
const float shellSkipFootprints=.25;

uint shellBoundaryKind(uint word) {
  return word==shellNeighbourNonManifold?shellBoundaryNonManifold:word==shellNeighbourFlipped?shellBoundaryFlipped:
         word==shellNeighbourDegenerate?shellBoundaryDegenerate:shellBoundaryOpen;
}

// A surface's shell data; valid when it has data of this version and the
// triangle lies in it.
struct ShellData {
  ShellWords words;
  uint triangles, vertices;
  bool valid;
};
ShellData shellData(Surface s,uint triangle) {
  ShellData d;
  d.words=ShellWords(s.shell);
  d.triangles=d.vertices=0u;
  d.valid=false;
  if(s.shell==0)return d;
  d.triangles=d.words.w[0];
  d.vertices=d.words.w[1];
  d.valid=(d.words.w[2]&255u)==shellVersion&&triangle<d.triangles;
  return d;
}
uint shellNeighbour(ShellData d,uint triangle,uint edge) { return d.words.w[shellHeaderDwords+triangle*3u+edge]; }
// Word 0 the welded direction, word 1 the depth limits and vertex flags.
uvec2 shellVertexWords(ShellData d,uint vertex) {
  uint base=shellHeaderDwords+3u*d.triangles+2u*vertex;
  return uvec2(d.words.w[base],d.words.w[base+1u]);
}
// How far the vertex lies from the mesh's nearest boundary edge (object units).
float shellBorderDistance(ShellData d,uint vertex) {
  return uintBitsToFloat(d.words.w[shellHeaderDwords+3u*d.triangles+2u*d.vertices+vertex]);
}
// rtx.displacement.shell.borderFade: how wide the relief fades out towards
// the mesh's borders, in D (0: borders stay open).
float shellBorderFade() { return float((frame.reliefConfig.x>>16)&255u)/16; }
vec3 shellDirection(uint packed) {
  ivec2 q=ivec2(int(packed<<16)>>16,int(packed)>>16);
  vec2 o=max(vec2(q)/32767.,vec2(-1));
  vec3 d=vec3(o,1-abs(o.x)-abs(o.y));
  float fold=max(-d.z,0.);
  d.x+=d.x>=0?-fold:fold;
  d.y+=d.y>=0?-fold:fold;
  return normalize(d);
}
// The fold guard's depth limit of a vertex, in object units along its unit
// direction: the half float in the low bits against it (orientation +1), the
// shortened one in bits 20-31 along it (-1).
float shellDepthLimit(uint word1,float orientation) {
  uint bits=orientation>0?(word1&0xffffu):((word1>>20)&0xfffu)<<3;
  return unpackHalf2x16(bits).x;
}

// One triangle's prism, in object space relative to its first vertex; UVs
// in the sampled texture's coordinates (mesh UV * s.uv.xy + s.uv.zw).
struct ShellPrism {
  uint triangle;
  vec3 p0, e1, e2;
  vec3 s0, f1, f2; // shell vector of vertex 0 (towards the viewer's side), s1 - s0, s2 - s0
  vec2 uv0, duv1, duv2;
  float maxStep, size; // shellMaxStepEdges of the shortest edge; the longest edge
  // The fade towards borders (shellFieldDepth): the relief's share at the
  // corners and what is added at the middle of the sides, as half floats, for
  // the registers a march keeps; shellNoFade: the triangle keeps its relief.
  uvec3 fade;
};
// X(x) - p0.
vec3 shellPosition(ShellPrism p,vec3 x) { return x.x*p.e1+x.y*p.e2-x.z*(p.s0+x.x*p.f1+x.y*p.f2); }
vec2 shellUv(ShellPrism p,vec3 x) { return p.uv0+x.x*p.duv1+x.y*p.duv2; }
vec3 shellBarycentrics(vec3 x) { return vec3(1-x.x-x.y,x.x,x.y); }
// x moved into its prism: barycentrics at least 0 (renormalised), h in [0, 1].
vec3 shellClamp(vec3 x) {
  vec3 b=max(shellBarycentrics(x),vec3(0));
  float sum=b.x+b.y+b.z;
  return vec3(sum>0?b.yz/sum:vec2(1./3),clamp(x.z,0.,1.));
}
// The field's depth at x where the height map's is `depth`: less within
// borderFade x D of a border and 0 on it, so the relief ends on the mesh's
// own edge, where a neighbouring mesh (another material's, say) carries on,
// and no ray under the surface can leave through that side. The share is
// linear between the corners' distances, plus a bump over each side that
// joins two corners on the border without being one (else a quad, whose
// corners all lie on it, would be flat). Along a side it depends on that side
// alone, so both its triangles agree.
float shellFieldDepth(ShellPrism p,float depth,vec3 x) {
  if(p.fade.x==shellNoFade)return depth;
  vec3 b=shellBarycentrics(x);
  vec2 f0=unpackHalf2x16(p.fade.x),f1=unpackHalf2x16(p.fade.y),f2=unpackHalf2x16(p.fade.z);
  return depth*clamp(dot(b,vec3(f0.x,f1.x,f2.x))+4*dot(b.yzx*b.zxy,vec3(f0.y,f1.y,f2.y)),0.,1.);
}
// How fast the share changes with t at most, for the cone steps.
float shellFadeRateOf(Surface s,ShellPrism p,float worldDepth,vec3 rate) {
  return p.fade.x==shellNoFade?0.:
         shellFadeRate*length(s.model[0].xyz)/(shellBorderFade()*worldDepth)*length(rate.x*p.e1+rate.y*p.e2);
}
bool shellFinite(vec3 v) { return !any(isnan(v))&&!any(isinf(v)); }

// A triangle as read from the mesh and the shell data; valid when it and its
// vertices lie inside the data.
struct ShellTriangle {
  vec3 positions[3];
  vec2 uvs[3];
  uvec2 words[3];
  vec3 border;      // shellBorderDistance of the vertices, with borderFade
  bvec3 borderSide; // the sides that are boundary edges
  bool valid;
};
// fade (a constant at each call site): with the relief's fade at borders, as
// the view march; the shadow march has none (shellShadowMarch).
ShellTriangle shellTriangleLoad(Surface s,ShellData d,uint t,bool fade) {
  ShellTriangle r;
  r.valid=t<d.triangles;
  uint safeTriangle=r.valid?t:0u;
  bool fades=shellBorderFade()>0;
  fade=fade&&fades;
  r.border=vec3(0);
  r.borderSide=bvec3(false);
  [[unroll]] for(uint k=0u;k<3u;++k) {
    uint vertex=s.indices.i[safeTriangle*3u+k];
    bool vertexValid=vertex<d.vertices;
    Vertex v=s.vertices.v[vertexValid?vertex:0u];
    r.positions[k]=v.position.xyz;
    r.uvs[k]=v.uv.xy*s.uv.xy+s.uv.zw;
    r.words[k]=shellVertexWords(d,vertexValid?vertex:0u);
    r.valid=r.valid&&vertexValid;
    if(fade) {
      r.border[k]=shellBorderDistance(d,vertexValid?vertex:0u);
      r.borderSide[k]=shellBoundary(shellNeighbour(d,safeTriangle,k));
    }
  }
  return r;
}
// Builds a loaded triangle's prism at world depth D, the shell vectors on the
// side orientation selects, each vertex's object depth capped at its fold
// limit with the fold guard. False when the triangle is not valid, a vertex
// did not weld, or the prism is degenerate.
bool shellPrismBuild(Surface s,ShellTriangle r,uint t,float worldDepth,float orientation,bool fade,
                     out ShellPrism p) {
  bool valid=r.valid;
  vec3 positions[3]=r.positions,shell[3];
  vec2 uvs[3]=r.uvs;
  [[unroll]] for(uint k=0u;k<3u;++k) {
    uvec2 words=r.words[k];
    vec3 direction=shellDirection(words.x)*orientation;
    // D / |M n| keeps the world depth along the shell direction under any
    // instance scale.
    float worldLength=length(mat3(s.model)*direction);
    float objectDepth=worldDepth/max(worldLength,1e-20);
    if((frame.reliefConfig.x&reliefFlagFoldGuard)!=0u)objectDepth=min(objectDepth,shellDepthLimit(words.y,orientation));
    shell[k]=direction*objectDepth;
    valid=valid&&(words.y&shellVertexUnwelded)==0u&&worldLength>0;
  }
  p.triangle=t;
  p.p0=positions[0];
  p.e1=positions[1]-positions[0];
  p.e2=positions[2]-positions[0];
  p.s0=shell[0];
  p.f1=shell[1]-shell[0];
  p.f2=shell[2]-shell[0];
  p.uv0=uvs[0];
  p.duv1=uvs[1]-uvs[0];
  p.duv2=uvs[2]-uvs[0];
  float e01=length(p.e1),e02=length(p.e2),e12=length(positions[2]-positions[1]);
  p.maxStep=shellMaxStepEdges*min(min(e01,e02),e12);
  p.size=max(max(e01,e02),e12);
  // The fade, as wide on every triangle (D in object units by the instance's
  // scale, not the capped shell vectors).
  p.fade=uvec3(shellNoFade);
  float width=fade?shellBorderFade():0.;
  if(width>0) {
    float perWidth=length(s.model[0].xyz)/(width*worldDepth);
    vec3 share=min(r.border*perWidth,vec3(shellFadeMost)); // (infinite without a border)
    if(min(share.x,min(share.y,share.z))<1) {
      vec3 side=mix(min(vec3(e12,e02,e01)*(shellFadeSide*perWidth),vec3(shellFadeMost)),vec3(0),
                    bvec3(r.borderSide.x||share.y+share.z>0,r.borderSide.y||share.z+share.x>0,
                          r.borderSide.z||share.x+share.y>0));
      p.fade=uvec3(packHalf2x16(vec2(share.x,side.x)),packHalf2x16(vec2(share.y,side.y)),
                   packHalf2x16(vec2(share.z,side.z)));
    }
  }
  return valid&&p.maxStep>0&&shellFinite(p.p0)&&shellFinite(p.s0+p.f1+p.f2);
}
bool shellPrismLoad(Surface s,ShellData d,uint t,float worldDepth,float orientation,bool fade,out ShellPrism p) {
  return shellPrismBuild(s,shellTriangleLoad(s,d,t,fade),t,worldDepth,orientation,fade,p);
}

// The inverse Jacobian at x, by rows (v * inverse applies it): J's columns
// are e1 - h f1, e2 - h f2 and -(s0 + b1 f1 + b2 f2). detSign is det(J)'s
// sign in a valid prism. False where the prism is inverted or degenerate.
bool shellJacobianInverse(ShellPrism p,vec3 x,float detSign,out mat3 jacobian) {
  vec3 shell=p.s0+x.x*p.f1+x.y*p.f2;
  vec3 c0=p.e1-x.z*p.f1,c1=p.e2-x.z*p.f2,c2=-shell;
  vec3 r01=cross(c0,c1);
  float det=dot(c2,r01);
  bool valid=det*detSign>shellMinCosine*length(r01)*length(shell);
  float invDet=valid?1/det:0;
  jacobian=mat3(cross(c1,c2)*invDet,cross(c2,c0)*invDet,r01*invDet);
  return valid;
}
// Solves X(x) = target (relative to p0) by Newton from x. On success x is
// the solution and inverse the last iteration's inverse Jacobian.
bool shellSolve(ShellPrism p,vec3 target,float detSign,inout vec3 x,out mat3 jacobian) {
  jacobian=mat3(0);
  float lastStep=1;
  [[dont_unroll]] for(uint i=0u;i<shellNewtonIterations;++i) {
    if(!shellJacobianInverse(p,x,detSign,jacobian))return false;
    vec3 dx=(shellPosition(p,x)-target)*jacobian;
    x-=dx;
    lastStep=max(max(abs(dx.x),abs(dx.y)),abs(dx.z));
    if(lastStep<shellNewtonTolerance)break;
  }
  return lastStep<shellNewtonAccept&&shellFinite(x);
}
// The face x lies on or beyond: a side (the most negative barycentric), then
// the top. After a step capped at exitFace, x within epsilon of it counts
// (the linearised exit undershoots on a curved prism). The bottom is never
// crossed: depth 1 is at or below the field everywhere.
bool shellOutside(vec3 x,bool exitLimited,uint exitFace,out uint face) {
  vec3 b=shellBarycentrics(x);
  face=shellFaceNone;
  float least=-shellBaryEpsilon;
  if(b.x<least) { least=b.x; face=0u; }
  if(b.y<least) { least=b.y; face=1u; }
  if(b.z<least)face=2u;
  if(face==shellFaceNone&&x.z<-shellDepthEpsilon)face=shellFaceTop;
  if(face==shellFaceNone&&exitLimited&&(exitFace==shellFaceTop?x.z<shellDepthEpsilon:b[exitFace]<shellBaryEpsilon))
    face=exitFace;
  return face!=shellFaceNone;
}
// Carries x across side edgeSlot into the neighbour, whose side neighbourSlot
// is the same edge run the other way; h is unchanged.
vec3 shellCarry(vec3 x,uint edgeSlot,uint neighbourSlot) {
  vec3 b=shellBarycentrics(x);
  float from=max(b[(edgeSlot+1u)%3u],0.),to=max(b[(edgeSlot+2u)%3u],0.),sum=from+to;
  float fromShare=sum>0?from/sum:.5,toShare=1-fromShare;
  vec3 carried=neighbourSlot==0u?vec3(0,toShare,fromShare):neighbourSlot==1u?vec3(fromShare,0,toShare)
                                                                            :vec3(toShare,fromShare,0);
  return vec3(carried.yz,x.z);
}
// The linearised distance along the ray to the prism's exit through a side,
// the top or the bottom, and which; 1e30 and shellFaceNone without one.
float shellExit(vec3 x,vec3 rate,out uint face) {
  vec3 b=shellBarycentrics(x),db=vec3(-(rate.x+rate.y),rate.x,rate.y);
  float exitT=1e30;
  face=shellFaceNone;
  [[unroll]] for(uint i=0u;i<3u;++i)
    if(db[i]<0) {
      float faceT=max(b[i],0.)/-db[i];
      if(faceT<exitT) { exitT=faceT; face=i; }
    }
  float faceT=rate.z<0?max(x.z,0.)/-rate.z:rate.z>0?max(1-x.z,0.)/rate.z:1e30;
  if(faceT<exitT) { exitT=faceT; face=rate.z<0?shellFaceTop:shellFaceBottom; }
  return exitT;
}
// Refines a crossing within one step in one prism, as reliefMarch does:
// bisections along t, a false-position step, then a final secant. A point
// whose solve fails keeps the interpolated end points. precisionT (along the
// ray, 0 for none) ends the bisections early.
void shellRefine(ReliefField f,ShellPrism p,vec3 entryRelative,vec3 direction,float detSign,float precisionT,
                 float aboveT,vec3 aboveX,float aboveGap,float belowT,vec3 belowX,float belowGap,out float hitT,
                 out vec3 hitX,inout uint steps) {
  uint bisections=reliefBinarySteps()>0u?reliefBinarySteps()-1u:0u;
  bool falsePosition=reliefBinarySteps()>0u;
  if(precisionT>0) {
    float bracket=belowT-aboveT;
    uint needed=bracket>precisionT?uint(ceil(log2(bracket/precisionT))):0u;
    if(needed<=bisections) { bisections=needed; falsePosition=false; }
  }
  uint refinements=bisections+(falsePosition?1u:0u);
  [[dont_unroll]] for(uint j=0u;j<refinements;++j) {
    float weight=j<bisections?.5:clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.);
    float middleT=mix(aboveT,belowT,weight);
    vec3 middleX=mix(aboveX,belowX,weight),solved=middleX;
    mat3 unused;
    if(shellSolve(p,entryRelative+middleT*direction,detSign,solved,unused))middleX=solved;
    middleX.z=min(middleX.z,1.);
    float middleGap=shellFieldDepth(p,reliefSample(f,shellUv(p,middleX)).x,middleX)-middleX.z;
    ++steps;
    if(middleGap>0) { aboveT=middleT; aboveX=middleX; aboveGap=middleGap; }
    else { belowT=middleT; belowX=middleX; belowGap=middleGap; }
  }
  float weight=clamp(aboveGap/max(aboveGap-belowGap,1e-6),0.,1.);
  hitT=mix(aboveT,belowT,weight);
  hitX=mix(aboveX,belowX,weight);
}

struct ShellResult {
  uint reason, steps, crossings, stepBudget;
  uint triangle;   // the result's triangle (the surface's own order)
  uint entryTriangle;
  vec2 bary;       // (b1, b2) in it
  float depth;     // h
  vec2 uv;         // sampled UV
  float distance;  // t, along the ray from the mesh hit
  uint boundary;   // shellBoundary*
  float orientation;
  vec3 entryNormal; // the hit triangle's face normal on the viewer's side, object space, not normalised
  // Where the ray leaves the relief for good, as t (below 0: not known): an
  // OUTER exit through the top, or out of steps while rising and close to it;
  // an exit through an open edge of the mesh.
  float exitDistance;
  float worldDepth;  // D
  // DISTANCE by the flat skip: triangle and orientation are the entry's, and
  // flatShell the shell vector at the hit (object space).
  bool flatSkipped;
  vec3 flatShell;
};
void shellResultSet(inout ShellResult r,uint reason,ShellPrism p,vec3 x,float t) {
  vec3 c=shellClamp(x);
  r.reason=reason;
  r.triangle=p.triangle;
  r.bary=c.xy;
  r.depth=c.z;
  r.uv=shellUv(p,c);
  r.distance=t;
  r.exitDistance=-1;
}
// A march out of steps or prisms: an OUTER exit while rising above the
// field, LIMIT otherwise. objectToWorld scales the prism's size to t.
bool shellLimitReached(inout ShellResult r,ShellPrism p,vec3 x,float t,float rateDepth,float gap,
                       float objectToWorld) {
  bool rising=rateDepth<0&&gap>0;
  shellResultSet(r,rising?shellOuter:shellLimit,p,x,t);
  if(rising) {
    float toTop=max(x.z,0.)/-rateDepth;
    if(toTop<=shellMaxTopExtrapolation*p.size*objectToWorld)r.exitDistance=t+toTop*(1+shellExitOvershoot);
  }
  return rising;
}
// The march budgets (frame.reliefConfig z, w) and the world depth D of a
// displaced surface (its material depth at referenceWorldUnitsPerUv, or by
// the triangle's own density: shellFollowDepth).
uint shellMaxSteps() { return frame.reliefConfig.z>>16; }
uint shellMaxPrisms() { return frame.reliefConfig.w&255u; }
uint shellMaxShadowPrisms() { return (frame.reliefConfig.w>>8)&255u; }
float shellWorldDepth(Surface s) {
  vec2 depths=reliefDepths(s);
  return (depths.x+depths.y)*frame.reliefDepth.z;
}
bool shellFollowsDepth() { return (frame.reliefConfig.x&reliefFlagFollowDepth)!=0u; }
// Layer 1's world depth on a triangle (reliefPrimaryRay): its density by
// world-unit depth's rule. The reference depth where the density is unknown.
float shellFollowDepth(Surface s,ShellTriangle r) {
  vec3 p0=(s.model*vec4(r.positions[0],1)).xyz;
  vec3 p1=(s.model*vec4(r.positions[1],1)).xyz,p2=(s.model*vec4(r.positions[2],1)).xyz;
  ReliefBase base;
  if(!reliefBase(p0,p1,p2,r.uvs[0],r.uvs[1],r.uvs[2],vec3(1./3),vec4(0),base))return shellWorldDepth(s);
  vec2 depths=reliefDepths(s);
  return (depths.x+depths.y)*reliefDepthScale(base.uvToWorld)*base.uvToWorld;
}
// Flat skip (frame.reliefTrim.y, in pixels): layer 1 runs where its relief
// lies within that many pixels of the shell's. It extends the relief along
// one direction, the shell's at the hit, over the flat triangle's plane. The
// shell's turns along an edge by the angle between its ends' directions, so
// over the ray's sideways reach under the surface, as a multiple of that
// edge, the relief moves by depth x sin(turn) x that multiple, and the mesh
// bends off the plane by half the reach x sin(turn) x that multiple (seen
// across the view: x its cosine). The worst edge counts. Without the shell's
// direction in layer 1 (reliefFlagFlatSkipFrame) the relief also moves by
// depth x sin(tilt) of the shell against the flat face. Remix Plus counts the
// first move alone, over the longest edge and at most one triangle, which is
// several pixels short at grazing views and on thin triangles.
bool shellFlatSkip(ShellPrism p,float worldDepth,vec3 faceNormal,float viewSin,float rayLength,float pixelWorld) {
  vec3 d0=normalize(p.s0),d1=normalize(p.s0+p.f1),d2=normalize(p.s0+p.f2);
  vec3 turnCos=clamp(vec3(dot(d0,d1),dot(d0,d2),dot(d1,d2)),vec3(0),vec3(1));
  vec3 edges=vec3(length(p.e1),length(p.e2),length(p.e2-p.e1))/rayLength;
  float viewCos=sqrt(max(1-viewSin*viewSin,0.)),reachDepths=viewCos/max(viewSin,1e-4);
  vec3 moves=sqrt(1-turnCos*turnCos)*(worldDepth*reachDepths/max(edges,vec3(1e-20)));
  float share=max(moves.x,max(moves.y,moves.z))*(1+.5*reachDepths*viewCos);
  if((frame.reliefConfig.x&reliefFlagFlatSkipFrame)==0u) {
    float tiltCos=min(min(abs(dot(faceNormal,d0)),min(abs(dot(faceNormal,d1)),abs(dot(faceNormal,d2)))),1.);
    share=max(share,sqrt(1-tiltCos*tiltCos));
  }
  // (Not a number compares false: the march runs.)
  return worldDepth/max(pixelWorld,1e-20)*share<=frame.reliefTrim.y;
}
// Distortion limit (frame.reliefTrim.z): on bumps no wider than the relief is
// deep, the shell's directions spread or squeeze the texture over the depth.
// True where an edge of the inner triangle is longer or shorter than the
// mesh's by more than the limit, or that triangle turns over. (The inner
// corners lie at p - s, so its edges are e - f; Remix Plus measures e + f,
// the same offset on the outer side.)
bool shellDistorted(ShellPrism p) {
  vec3 inner1=p.e1-p.f1,inner2=p.e2-p.f2;
  vec3 ratio=vec3(length(inner1),length(inner2),length(inner2-inner1))/
             max(vec3(length(p.e1),length(p.e2),length(p.e2-p.e1)),vec3(1e-20));
  vec3 stretch=max(ratio,1/max(ratio,vec3(1e-6)));
  bool kept=max(stretch.x,max(stretch.y,stretch.z))<=frame.reliefTrim.z&&
            dot(cross(inner1,inner2),cross(p.e1,p.e2))>0;
  return !kept;
}
// A side of the triangle is an open edge of the mesh, where only the shell
// ends the relief at the edge.
bool shellOpenEdge(ShellData d,uint triangle) {
  bool open=false;
  [[unroll]] for(uint e=0u;e<3u;++e) {
    uint word=shellNeighbour(d,triangle,e);
    open=open||(shellBoundary(word)&&shellBoundaryKind(word)==shellBoundaryOpen);
  }
  return open;
}
// Shell tracing runs this frame (a hand-off distance) and s has data.
bool shellSurface(Surface s) { return frame.reliefShell.x>0&&s.shell!=0&&reliefSurface(s); }

// The march of the view ray that met triangle `triangle` of s at barycentrics
// bary. direction: the world ray direction (toward the surface; any length).
// gx, gy: the pixel's footprint in sampled UV; viewDistance: the hit's
// distance from the camera along the possibly reflected ray; pixelWorld: a
// pixel's world size there. Returns false where layer 1 must run instead.
bool shellMarch(Surface s,uint triangle,vec3 bary,vec3 direction,vec2 gx,vec2 gy,float viewDistance,float pixelWorld,
                out ShellResult r) {
  r.reason=shellOff;
  r.steps=r.crossings=0u;
  r.stepBudget=1u;
  r.triangle=r.entryTriangle=triangle;
  r.bary=bary.yz;
  r.depth=0;
  r.uv=vec2(0);
  r.distance=0;
  r.boundary=shellBoundaryOpen;
  r.orientation=1;
  r.entryNormal=vec3(0);
  r.exitDistance=-1;
  r.worldDepth=0;
  r.flatSkipped=false;
  r.flatShell=vec3(0);
  if(!shellSurface(s)||s.uv.x==0||s.uv.y==0)return false;
  r.reason=shellNoData;
  ShellData d=shellData(s,triangle);
  if(!d.valid)return false;
  if(viewDistance>frame.reliefShell.x) {
    r.reason=shellDistance;
    r.distance=viewDistance;
    return false;
  }
  r.reason=shellFailed;
  bool follow=shellFollowsDepth();
  ShellTriangle entry;
  float worldDepth;
  if(follow) {
    entry=shellTriangleLoad(s,d,triangle,true);
    worldDepth=shellFollowDepth(s,entry);
  } else worldDepth=shellWorldDepth(s);
  if(!(worldDepth>0))return false;
  // The pixel hand-off: where D is under minDepthPixels, layer 1 looks (close
  // to) the same.
  if(worldDepth<frame.reliefTrim.x*pixelWorld) {
    r.reason=shellDistance;
    r.distance=viewDistance;
    return false;
  }
  if(!follow)entry=shellTriangleLoad(s,d,triangle,true);
  r.worldDepth=worldDepth;
  // The view ray in object space, not normalised: t stays a world distance.
  vec3 rayDirection=inverse(mat3(s.model))*normalize(direction);
  float rayLength=length(rayDirection);
  if(!(rayLength>0))return false;
  // The inner shell lies on the mesh's far side from the viewer: the hit
  // triangle picks the side (the welded directions follow the winding; each
  // side has its own fold limits). With the shell vectors on the viewer's
  // side, det(J) of a valid prism has the sign of -orientation.
  ShellPrism p;
  float orientation=dot(rayDirection,cross(entry.positions[1]-entry.positions[0],
                                           entry.positions[2]-entry.positions[0]))<0?1.:-1.;
  if(!shellPrismBuild(s,entry,triangle,worldDepth,orientation,true,p))return false;
  float detSign=-orientation;
  r.orientation=orientation;
  r.entryNormal=cross(p.e1,p.e2)*orientation;
  // (Layer 1 has no fade towards borders: where the relief fades, the shell
  // stays, or the two would meet in a step.)
  if(p.fade.x==shellNoFade&&(frame.reliefTrim.y>0||frame.reliefTrim.z>1)) {
    vec3 faceNormal=normalize(r.entryNormal);
    // The sine of the ray's angle above the triangle.
    float viewSin=clamp(abs(dot(faceNormal,rayDirection))/rayLength,0.,1.);
    if(frame.reliefTrim.y>0&&shellFlatSkip(p,worldDepth,faceNormal,viewSin,rayLength,pixelWorld)) {
      r.reason=shellDistance;
      r.distance=viewDistance;
      r.flatSkipped=true;
      r.flatShell=p.s0+bary.y*p.f1+bary.z*p.f2;
      return false;
    }
    // The shell stays at grazing views, where it carves the outline, and at
    // open edges of the mesh.
    if(frame.reliefTrim.z>1&&viewSin>frame.reliefTrim.w&&shellDistorted(p)&&!shellOpenEdge(d,triangle)) {
      r.reason=shellDistance;
      r.distance=viewDistance;
      return false;
    }
  }
  vec3 x=vec3(bary.yz,0);
  vec3 entryPoint=p.p0+shellPosition(p,x),entryRelative=entryPoint-p.p0;
  mat3 jacobian;
  if(!shellJacobianInverse(p,x,detSign,jacobian))return false;
  // dx/dt along the ray: (db1/dt, db2/dt, dh/dt).
  vec3 rate=rayDirection*jacobian;
  if(!(rate.z>0))return false;
  ReliefField f=reliefField(s);
  // Linear steps are 1/N in depth, N from the view angle as in layer 1:
  // rate.z D is the cosine between the ray and the shell direction.
  float samples=reliefSamples(vec3(0,0,clamp(rate.z*worldDepth,0.,1.)));
  float minStepDepth=1/samples,rateFloor=shellMinRate/worldDepth,objectMaxStepScale=1/rayLength;
  // Step LOD: every step covers at least lodUv of texture, and a march whose
  // whole travel is below a quarter footprint takes one sample.
  vec2 entryUvRate=p.duv1*rate.x+p.duv2*rate.y;
  float footprintUv=frame.reliefParams.x>0?reliefViewFootprint(gx,gy,entryUvRate):0.;
  float lodUv=footprintUv>0?footprintUv/frame.reliefParams.x:0.;
  if(lodUv>0&&length(entryUvRate)/rate.z*frame.reliefParams.x<shellSkipFootprints*footprintUv) {
    // The depth at the mesh's UV places the hit, in the entry triangle's
    // linearisation.
    vec2 entryUv=shellUv(p,x);
    float depth=shellFieldDepth(p,reliefSample(f,entryUv).x,x),t=depth/rate.z;
    r.reason=shellHit;
    r.steps=1u;
    r.depth=depth;
    r.distance=t;
    r.uv=entryUv+entryUvRate*t;
    r.bary=shellClamp(x+rate*t).xy;
    return true;
  }
  uint maxPrisms=shellMaxPrisms();
  // Grazing steps: under grazingAngle above the surface the budget rises
  // linearly to grazingMaxSteps along it (those views need the most steps and
  // are few pixels).
  float budget=float(shellMaxSteps());
  if(frame.reliefShell.y>budget&&frame.reliefSoft.w>0)
    budget=mix(budget,frame.reliefShell.y,clamp(1-clamp(rate.z*worldDepth,0.,1.)/frame.reliefSoft.w,0.,1.));
  uint maxSteps=max(min(uint(budget+.5),reliefConeSteps()+uint(ceil(samples))+1u+shellStepsPerCrossing*maxPrisms),1u);
  r.stepBudget=maxSteps;
  float t=0;
  uint coneStepsLeft=reliefConeSteps();
  // The last sample above the field in the current prism; the current one.
  bool hasAbove=false;
  float aboveT=0,aboveGap=0,gap=0;
  vec3 aboveX=x;
  vec2 depthCone=vec2(0),sampleUv=vec2(0);
  // x lies on or beyond pendingFace. From a step, the field is sampled once
  // more first (its crossing may lie within that step); from a crossing it
  // crosses on. keepSample: the crossing may keep the last sample.
  bool pending=false,pendingFromStep=false,keepSample=false;
  uint pendingFace=shellFaceNone;
  // Every iteration counts a bounded step or crossing.
  uint iterationLimit=maxSteps+maxPrisms+2u;
  [[dont_unroll]] for(uint iteration=0u;iteration<iterationLimit;++iteration) {
    if(!pending||pendingFromStep) {
      if(!keepSample) {
        sampleUv=shellUv(p,x);
        depthCone=reliefSample(f,sampleUv);
      }
      keepSample=false;
      gap=shellFieldDepth(p,depthCone.x,x)-x.z;
      if(gap<=0) {
        float hitT=t;
        vec3 hitX=x;
        if(hasAbove) {
          float uvRate=length(p.duv1*rate.x+p.duv2*rate.y);
          float precisionT=lodUv>0&&uvRate>0?.5*lodUv/uvRate:0.;
          shellRefine(f,p,entryRelative,rayDirection,detSign,precisionT,aboveT,aboveX,aboveGap,t,x,gap,hitT,hitX,
                      r.steps);
        }
        shellResultSet(r,shellHit,p,hitX,hitT);
        return true;
      }
    }
    if(pending) {
      pending=false;
      if(pendingFace==shellFaceTop) {
        shellResultSet(r,shellOuter,p,x,t);
        r.exitDistance=t;
        return true;
      }
      if(r.crossings>=maxPrisms||r.steps>=maxSteps)
        return shellLimitReached(r,p,x,t,rate.z,gap,objectMaxStepScale);
      bool crossingFromStep=pendingFromStep;
      uint word=shellNeighbour(d,p.triangle,pendingFace);
      bool boundary=shellBoundary(word);
      if(boundary&&shellBorderFade()>0) {
        // The relief ends there: straight from a crossing, past a corner on
        // the border (from a step the field's depth of 0 stops the ray).
        shellResultSet(r,shellHit,p,x,t);
        return true;
      }
      ShellPrism next;
      if(boundary||!shellPrismLoad(s,d,word&shellNeighbourMask,worldDepth,orientation,true,next)) {
        shellResultSet(r,shellBoundaryExit,p,x,t);
        r.boundary=boundary?shellBoundaryKind(word):shellBoundaryBlocked;
        if(r.boundary==shellBoundaryOpen)r.exitDistance=t;
        return true;
      }
      vec3 nextX=shellCarry(x,pendingFace,word>>30);
      vec3 nextEntryRelative=entryPoint-next.p0;
      mat3 nextJacobian;
      if(!shellSolve(next,nextEntryRelative+t*rayDirection,detSign,nextX,nextJacobian)) {
        shellResultSet(r,shellNoSolve,p,x,t);
        return false;
      }
      p=next;
      x=nextX;
      x.z=min(x.z,1.);
      jacobian=nextJacobian;
      entryRelative=nextEntryRelative;
      rate=rayDirection*jacobian;
      ++r.crossings;
      ++r.steps;
      // Cone steps restart in every prism; no bracket spans a crossing.
      coneStepsLeft=reliefConeSteps();
      hasAbove=false;
      pending=shellOutside(x,false,shellFaceNone,pendingFace);
      pendingFromStep=false;
      float uvExtent=max(length(p.duv1),length(p.duv2));
      keepSample=crossingFromStep&&!pending&&length(shellUv(p,x)-sampleUv)<=shellUvContinuity*uvExtent;
      continue;
    }
    if(r.steps>=maxSteps)return shellLimitReached(r,p,x,t,rate.z,gap,objectMaxStepScale);
    // The step along the ray: a is dh/dt, uvRate |duv/dt|.
    float a=rate.z,uvRate=length(p.duv1*rate.x+p.duv2*rate.y);
    float dt=minStepDepth/max(a,rateFloor);
    bool coneStep=false;
    if(coneStepsLeft>0u&&depthCone.y>0) {
      // Above the field while t (a + b / c) < gap; never shorter than linear.
      // (The fade raises the field as well.)
      dt=max(dt,gap/(shellConeSafety*(max(a,0.)+uvRate/depthCone.y+shellFadeRateOf(s,p,worldDepth,rate))));
      coneStep=true;
    }
    if(lodUv>0&&uvRate>0)dt=max(dt,lodUv/uvRate);
    dt=min(dt,p.maxStep*objectMaxStepScale);
    uint exitFace;
    float exitT=shellExit(x,rate,exitFace);
    bool exitLimited=false;
    if(exitT<=dt) {
      dt=exitT*(1+shellExitOvershoot)+shellExitNudge*p.size*objectMaxStepScale;
      exitLimited=exitFace<3u||exitFace==shellFaceTop;
    }
    hasAbove=true;
    aboveT=t;
    aboveX=x;
    aboveGap=gap;
    t+=dt;
    // Newton starts from the linear prediction.
    vec3 nextX=x+rate*dt;
    if(!shellSolve(p,entryRelative+t*rayDirection,detSign,nextX,jacobian)) {
      shellResultSet(r,shellNoSolve,p,aboveX,aboveT);
      return false;
    }
    x=nextX;
    // Depth 1 is at or below the field everywhere.
    x.z=min(x.z,1.);
    rate=rayDirection*jacobian;
    ++r.steps;
    if(coneStep)--coneStepsLeft;
    pending=shellOutside(x,exitLimited,exitFace,pendingFace);
    pendingFromStep=true;
  }
  return shellLimitReached(r,p,x,t,rate.z,gap,objectMaxStepScale);
}
// The shell's direction at a flat-skipped hit, for layer 1 (world; zero: the
// frame's own normal).
vec3 shellFlatFrame(Surface s,ShellResult r) {
  return r.flatSkipped&&(frame.reliefConfig.x&reliefFlagFlatSkipFrame)!=0u?mat3(s.model)*r.flatShell:vec3(0);
}
// Whether layer 1's record of a flat-skipped hit keeps the shell's shadows:
// it then names the entry triangle and the shell's side as a shell hit's.
// (Not with the distance fade, which layer 1's own shadows follow.)
bool shellFlatShadows(ShellResult r) {
  return r.flatSkipped&&!(frame.reliefSoft.y>frame.reliefSoft.z)&&(frame.reliefConfig.x&reliefFlagShellShadows)!=0u&&
         (frame.reliefConfig.x&reliefFlagFlatSkipShadows)!=0u;
}

// The world size of one unit of sampled UV on triangle t of s (0 unknown).
// units (for reliefWallNormal): that of one unit along U and along V.
float shellUvToWorld(Surface s,uint t,out vec2 units) {
  vec3 p[3];
  vec2 uv[3];
  [[unroll]] for(uint k=0u;k<3u;++k) {
    Vertex v=s.vertices.v[s.indices.i[t*3u+k]];
    p[k]=(s.model*vec4(v.position.xyz,1)).xyz;
    uv[k]=v.uv.xy*s.uv.xy+s.uv.zw;
  }
  ReliefBase base;
  bool known=reliefBase(p[0],p[1],p[2],uv[0],uv[1],uv[2],vec3(1./3),vec4(0),base);
  units=vec2(length(base.tangent),length(base.bitangent))*base.uvToWorld;
  return known?base.uvToWorld:0.;
}
// The frame of a HIT for shading (Remix Plus's sccrShellReframe): the
// result triangle's face normal (world, unit, on the side the march entered
// from) and its tangent basis (materialBasis; z the interpolated vertex
// normal on that side), and uvScale, the entry triangle's UV density over
// the result's, for the pixel's UV gradients. False when that face looks
// away from the viewer (toward: unit world direction to the eye) or lies
// more than 60 degrees from the hit's face: the light rays leave the hit
// position along the stored normal and would start behind the hit face.
// Layer 1 shades there instead.
bool shellReframe(Surface s,ShellResult r,vec3 toward,out vec3 faceNormal,out mat3 basis,out float uvScale) {
  Vertex v[3];
  [[unroll]] for(uint k=0u;k<3u;++k)v[k]=s.vertices.v[s.indices.i[r.triangle*3u+k]];
  mat3 toWorld=transpose(inverse(mat3(s.model)));
  vec3 e1=v[1].position.xyz-v[0].position.xyz,e2=v[2].position.xyz-v[0].position.xyz;
  faceNormal=toWorld*(cross(e1,e2)*r.orientation);
  vec3 entry=toWorld*r.entryNormal;
  basis=mat3(1);
  uvScale=1;
  float lf=length(faceNormal),le=length(entry);
  if(!(lf>0)||!(le>0))return false;
  faceNormal/=lf;
  if(!(dot(faceNormal,toward)>0)||!(dot(faceNormal,entry/le)>shellReframeMinCos))return false;
  vec3 w=vec3(1-r.bary.x-r.bary.y,r.bary);
  vec3 smoothNormal=toWorld*(vertexNormal(v[0])*w.x+vertexNormal(v[1])*w.y+vertexNormal(v[2])*w.z);
  float ls=length(smoothNormal);
  smoothNormal=ls>0?smoothNormal/ls*(dot(smoothNormal,faceNormal)<0?-1.:1.):faceNormal;
  basis=materialBasis(smoothNormal,mat3(s.model)*e1,mat3(s.model)*e2,v[1].uv.xy-v[0].uv.xy,v[2].uv.xy-v[0].uv.xy);
  // The entry's density over the result's (one call site for both).
  float density[2];
  vec2 units;
  [[dont_unroll]] for(uint i=0u;i<2u;++i)density[i]=shellUvToWorld(s,i==0u?r.entryTriangle:r.triangle,units);
#ifdef RELIEF_WALLS
  reliefWallDepth=r.worldDepth;
  reliefWallUnits=units;
#endif
  if(density[0]>0&&density[1]>0)uvScale=density[0]/density[1];
  return true;
}

// Shell shadows. A shell pixel's record holds the result's triangle and
// orientation and its mesh UV; the carved point is there at the field's depth.
// Direct light marches from it outward through the same prisms, with the
// view march's solve, crossing and step rules; the visibility matches
// reliefVisibility's: the furthest occluder counts, measured where the light
// ray leaves it, from 1 at half a step of depth to 0 at 1.5 steps. Every
// other way out keeps the visibility so far, since the scene's shadow ray is
// traced anyway.
// The light sees the relief without its fade at borders. The fade is there to
// close the mesh's outline for the eye; for a light at a low angle it is a
// ridge as high as D along every border, whose shadow, straight as the mesh's
// edges, falls across the ground beside it. Near a border the shadow is so
// that of the whole relief at the same texel, the carved point up to D deeper
// than the drawn one, and a light ray that leaves through the border is lit
// from there on.
struct ShellCarved {
  ShellData d;
  ShellPrism p;
  vec3 x; // (b1, b2, h) with h the field's depth there
  float orientation, worldDepth;
  vec2 depthCone;
  bool inside; // the texel lies in the record's triangle (always for a shell hit)
};
// False when there is no data, D is 0, the prism does not load or its UVs are
// degenerate.
bool shellCarvedLoad(Surface s,ReliefField f,uvec4 record,out ShellCarved c) {
  uint triangle=reliefTriangle(record);
  c.d=shellData(s,triangle);
  c.x=vec3(0);
  c.orientation=reliefShellOrientation(record);
  c.worldDepth=shellWorldDepth(s);
  c.depthCone=vec2(0);
  c.inside=true;
  if(!c.d.valid)return false;
  // The view march's D is the entry triangle's, which the record does not
  // hold; the result triangle's stands in for it (they differ only where the
  // texture's density changes between the two).
  ShellTriangle loaded=shellTriangleLoad(s,c.d,triangle,false);
  if(shellFollowsDepth())c.worldDepth=shellFollowDepth(s,loaded);
  if(!(c.worldDepth>0)||!shellPrismBuild(s,loaded,triangle,c.worldDepth,c.orientation,false,c.p))return false;
  // UVs are affine in (b1, b2): duv1 b1 + duv2 b2 = uv - uv0.
  float det=c.p.duv1.x*c.p.duv2.y-c.p.duv1.y*c.p.duv2.x;
  if(!(abs(det)>1e-6*length(c.p.duv1)*length(c.p.duv2)))return false;
  vec2 uv=uintBitsToFloat(record.xy)*s.uv.xy+s.uv.zw,d=uv-c.p.uv0;
  c.depthCone=reliefSample(f,uv);
  vec3 x=vec3((d.x*c.p.duv2.y-d.y*c.p.duv2.x)/det,(c.p.duv1.x*d.y-c.p.duv1.y*d.x)/det,0);
  x.z=c.depthCone.x;
  vec3 b=shellBarycentrics(x);
  c.inside=min(b.x,min(b.y,b.z))>=-shellCarvedInsideTolerance;
  c.x=shellClamp(x);
  return shellFinite(c.x);
}
// What a shadow march found. reason HIT: an occluder darkened it to 0;
// OUTER: it left through the mesh, or there was nothing to march; BOUNDARY,
// LIMIT, SOLVE: it stopped there and is lit from there on; FAILED: the light
// does not leave the shell at the texel (lit: the shading normal decides).
// exited (OUTER): where the light ray left through the mesh and that
// triangle's outward normal (object space, not normalised); the scene's
// shadow ray starts there, so the uncarved triangles the march walked through
// do not shadow it.
struct ShellShadow {
  uint reason, steps, crossings, stepBudget;
  float visibility, worldDepth;
  bool exited;
  vec3 exitPosition, exitNormal;
};
void shellShadowExit(inout ShellShadow r,ShellPrism p,vec3 position,float visibility) {
  r.reason=shellOuter;
  r.visibility=clamp(visibility,0.,1.);
  r.exited=true;
  r.exitPosition=position;
  // The triangle's normal on the side its shell vectors point to.
  vec3 n=cross(p.e1,p.e2);
  r.exitNormal=dot(n,p.s0+(p.f1+p.f2)/3)>=0?n:-n;
}
// The march toward unit world direction `light` from the carved point of
// the shell pixel `record` of s. False without a carved point. Cones step
// only with conservative cones, since relaxed cones bound only rays entering
// the field.
bool shellShadowMarch(Surface s,uvec4 record,vec3 light,out ShellShadow r) {
  r.reason=shellNoData;
  r.visibility=1;
  r.steps=r.crossings=0u;
  r.stepBudget=1u;
  r.exited=false;
  r.exitPosition=r.exitNormal=vec3(0);
  r.worldDepth=0;
  ReliefField f=reliefField(s);
  f.cones=f.cones&&(frame.reliefConfig.x&reliefFlagConservativeCones)!=0u;
  ShellCarved c;
  if(!shellCarvedLoad(s,f,record,c))return false;
  // A flat-skipped pixel's texel, placed by layer 1, may lie outside the
  // record's triangle: no prism to start from.
  if((frame.reliefConfig.x&reliefFlagFlatSkipShadows)!=0u&&!c.inside)return false;
  r.worldDepth=c.worldDepth;
  ShellPrism p=c.p;
  vec3 x=c.x,entryPoint=p.p0+shellPosition(p,x),entryRelative=entryPoint-p.p0;
  float texelDepth=x.z;
  // A texel on top of the field has no relief above it.
  if(!(texelDepth>0)) {
    shellShadowExit(r,p,entryPoint,1);
    return true;
  }
  float detSign=-c.orientation,worldDepth=c.worldDepth;
  vec3 rayDirection=inverse(mat3(s.model))*light;
  float rayLength=length(rayDirection);
  mat3 jacobian;
  r.reason=shellFailed;
  if(!(rayLength>0)||!shellJacobianInverse(p,x,detSign,jacobian))return true;
  vec3 rate=rayDirection*jacobian;
  if(!(rate.z<0))return true;
  // Linear steps are 1/N in depth as in reliefVisibility; -rate.z D is the
  // cosine between the light and the shell direction.
  float minStepDepth=1/reliefSamples(vec3(0,0,clamp(-rate.z*worldDepth,0.,1.)));
  float rateFloor=shellMinRate/worldDepth,objectMaxStepScale=1/rayLength;
  // Step LOD in the height map's texels (a light ray has no pixel
  // footprint); a light ray whose travel to the top is under a quarter of
  // that is lit.
  float lodUv=frame.reliefParams.x>0?reliefTexelUv(f)/frame.reliefParams.x:0.;
  float entryUvRate=length(p.duv1*rate.x+p.duv2*rate.y);
  if(lodUv>0&&entryUvRate*texelDepth/-rate.z<shellSkipFootprints*lodUv) {
    shellShadowExit(r,p,entryPoint+rayDirection*(texelDepth/-rate.z),1);
    return true;
  }
  // The ramp's step in depth; refinement stops at an eighth of it.
  float rampStep=minStepDepth;
  if(lodUv>0&&entryUvRate>0)rampStep=max(rampStep,lodUv*-rate.z/entryUvRate);
  rampStep=min(rampStep,texelDepth);
  // Progress along the light ray is depth at the texel's rate, s = t
  // (-dh/dt); a point below the field at s >= 1.5 ramp steps lies inside an
  // occluder.
  float progressRate=-rate.z,occludedT=1.5*rampStep/progressRate;
  float precisionT=lodUv>0?.125*rampStep/max(-rate.z,rateFloor):0.;
  // Soft self-shadows as layer 1's (reliefSoftTerm), the light's elevation
  // over the shell from its sine, -rate.z D.
  float penumbra=0;
  if(reliefSoftCapable&&frame.reliefSoft.x>0) {
    float sine=clamp(progressRate*worldDepth,1e-4,1.);
    penumbra=reliefPenumbra(sqrt(1-sine*sine)/sine);
  }
  uint maxPrisms=shellMaxShadowPrisms();
  uint maxSteps=max(min(shellMaxSteps(),reliefConeShadowSteps()+uint(ceil(texelDepth/rampStep))+1u+
                                         shellStepsPerCrossing*maxPrisms),1u);
  r.stepBudget=maxSteps;
  float t=0,visibility=1,gap=0;
  uint coneStepsLeft=reliefConeShadowSteps();
  // The current sample: it starts at the texel, on the field.
  vec2 depthCone=c.depthCone;
  bool sampleHere=false;
  // The last sample inside an occluder; belowAcross: a crossing came after
  // it, so where the light ray leaves the occluder is interpolated.
  bool hasBelow=false,belowAcross=false;
  float belowT=0,belowGap=0;
  vec3 belowX=x;
  bool pending=false,pendingFromStep=false;
  uint pendingFace=shellFaceNone;
  uint iterationLimit=maxSteps+maxPrisms+2u;
  [[dont_unroll]] for(uint iteration=0u;iteration<iterationLimit;++iteration) {
    if(!pending||pendingFromStep) {
      if(sampleHere) {
        depthCone=reliefSample(f,shellUv(p,x));
        gap=depthCone.x-x.z;
        if(gap<=0) {
          if(t>=occludedT) {
            r.reason=shellHit;
            r.visibility=0;
            return true;
          }
          hasBelow=true;
          belowAcross=false;
          belowT=t;
          belowX=x;
          belowGap=gap;
        } else if(hasBelow) {
          // The light ray left an occluder since the last sample.
          float leaveT;
          if(belowAcross)leaveT=mix(belowT,t,clamp(-belowGap/max(gap-belowGap,1e-6),0.,1.));
          else {
            vec3 leaveX;
            shellRefine(f,p,entryRelative,rayDirection,detSign,precisionT,t,x,gap,belowT,belowX,belowGap,leaveT,
                        leaveX,r.steps);
          }
          hasBelow=false;
          visibility=min(visibility,clamp(1.5-leaveT*progressRate/rampStep,0.,1.));
          if(visibility<=0) {
            r.reason=shellHit;
            r.visibility=0;
            return true;
          }
        }
        if(reliefSoftCapable&&gap>0)visibility=min(visibility,reliefSoftTerm(gap,t*progressRate,rampStep,penumbra,0));
      }
      sampleHere=true;
    }
    r.visibility=visibility;
    if(pending) {
      pending=false;
      if(pendingFace==shellFaceTop) {
        shellShadowExit(r,p,entryPoint+t*rayDirection,visibility);
        return true;
      }
      r.reason=shellLimit;
      if(r.crossings>=maxPrisms||r.steps>=maxSteps)return true;
      uint word=shellNeighbour(c.d,p.triangle,pendingFace);
      ShellPrism next;
      r.reason=shellBoundaryExit;
      if(shellBoundary(word)||
         !shellPrismLoad(s,c.d,word&shellNeighbourMask,worldDepth,c.orientation,false,next))return true;
      vec3 nextX=shellCarry(x,pendingFace,word>>30),nextEntryRelative=entryPoint-next.p0;
      mat3 nextJacobian;
      r.reason=shellNoSolve;
      if(!shellSolve(next,nextEntryRelative+t*rayDirection,detSign,nextX,nextJacobian))return true;
      p=next;
      x=nextX;
      x.z=min(x.z,1.);
      jacobian=nextJacobian;
      entryRelative=nextEntryRelative;
      rate=rayDirection*jacobian;
      ++r.crossings;
      ++r.steps;
      coneStepsLeft=reliefConeShadowSteps();
      belowAcross=hasBelow;
      pending=shellOutside(x,false,shellFaceNone,pendingFace);
      pendingFromStep=false;
      continue;
    }
    r.reason=shellLimit;
    if(r.steps>=maxSteps)return true;
    // As the view march, with |dh/dt|: the light ray rises unless the
    // prisms curve round it.
    float a=rate.z,uvRate=length(p.duv1*rate.x+p.duv2*rate.y);
    float dt=minStepDepth/max(abs(a),rateFloor);
    bool coneStep=false;
    if(gap>0&&coneStepsLeft>0u&&depthCone.y>0) {
      dt=max(dt,gap/(shellConeSafety*(max(a,0.)+uvRate/depthCone.y)));
      coneStep=true;
    }
    if(lodUv>0&&uvRate>0)dt=max(dt,lodUv/uvRate);
    dt=min(dt,p.maxStep*objectMaxStepScale);
    uint exitFace;
    float exitT=shellExit(x,rate,exitFace);
    bool exitLimited=false;
    if(exitT<=dt) {
      dt=exitT*(1+shellExitOvershoot)+shellExitNudge*p.size*objectMaxStepScale;
      exitLimited=exitFace<3u||exitFace==shellFaceTop;
    }
    t+=dt;
    vec3 nextX=x+rate*dt;
    r.reason=shellNoSolve;
    if(!shellSolve(p,entryRelative+t*rayDirection,detSign,nextX,jacobian))return true;
    x=nextX;
    x.z=min(x.z,1.);
    rate=rayDirection*jacobian;
    ++r.steps;
    if(coneStep)--coneStepsLeft;
    pending=shellOutside(x,exitLimited,exitFace,pendingFace);
    pendingFromStep=true;
  }
  r.reason=shellLimit;
  return true;
}
// The self-shadow of the shell pixel `record` of s toward unit world
// direction light. False without a carved point (layer 1's self-shadow runs
// instead). march (a constant at each call site): full detail with shell
// shadows on marches the prisms; otherwise reliefVisibility runs at the
// carved texel in the carved triangle's frame, at the shell's depth along
// its normal there (with the fold guard's cap), footprintUv as there. After a
// march that left through the mesh, hasExit, exitPosition and exitNormal:
// the world exit lifted shellShadowExitOffset x D off the exit triangle along
// its outward unit normal, where the scene's shadow ray starts.
bool shellShadowVisibility(Surface s,uvec4 record,vec3 light,bool march,float footprintUv,out float visibility,
                           out bool hasExit,out vec3 exitPosition,out vec3 exitNormal) {
  visibility=1;
  hasExit=false;
  exitPosition=exitNormal=vec3(0);
  if(!reliefShellPixel(record)||s.shell==0)return false;
  if(march&&footprintUv<0&&(frame.reliefConfig.x&reliefFlagShellShadows)!=0u) {
    ShellShadow r;
    if(shellShadowMarch(s,record,light,r)) {
      visibility=r.visibility;
      if(r.exited) {
        vec3 n=transpose(inverse(mat3(s.model)))*r.exitNormal;
        float l=length(n);
        exitNormal=l>0?n/l:light;
        exitPosition=(s.model*vec4(r.exitPosition,1)).xyz+exitNormal*(shellShadowExitOffset*r.worldDepth);
        hasExit=shellFinite(exitPosition)&&shellFinite(exitNormal);
      }
      return true;
    }
    // Only a flat-skipped pixel can go on, in its triangle's frame.
    if((frame.reliefConfig.x&reliefFlagFlatSkipShadows)==0u)return false;
  }
  ShellCarved c;
  if(!shellCarvedLoad(s,reliefField(s),record,c))return false;
  vec3 p0=(s.model*vec4(c.p.p0,1)).xyz;
  vec3 p1=p0+mat3(s.model)*c.p.e1,p2=p0+mat3(s.model)*c.p.e2;
  ReliefBase base;
  if(!reliefBase(p0,p1,p2,c.p.uv0,c.p.uv0+c.p.duv1,c.p.uv0+c.p.duv2,shellBarycentrics(c.x),vec4(0),base))return false;
  vec3 normal=transpose(inverse(mat3(s.model)))*(cross(c.p.e1,c.p.e2)*c.orientation);
  float l=length(normal);
  if(!(l>0))return false;
  normal/=l;
  vec3 shell=mat3(s.model)*(c.p.s0+c.x.x*c.p.f1+c.x.y*c.p.f2);
  vec2 depths=reliefDepths(s);
  float depthScale=abs(dot(shell,normal))/((depths.x+depths.y)*base.uvToWorld);
  if(!(depthScale>0)||isinf(depthScale))return false;
  vec3 frameLight=inverse(mat3(base.tangent,base.bitangent,normal))*light;
  float frameLength=length(frameLight);
  if(!(frameLength>0))return false;
  visibility=reliefVisibility(s,uintBitsToFloat(record.xy)*s.uv.xy+s.uv.zw,frameLight/frameLength,depthScale,
                              footprintUv,0);
  if(isnan(visibility))visibility=1;
  return true;
}
// Debug view 23 (Shell Shadow Steps), toward the sun: the shadow march's
// steps over its budget, green (few) to red (all), dimmed to 0.4 where fully
// shadowed; blue, the light does not leave the shell at the texel; grey, no
// carved point; black, no shell pixel or shell shadows off.
vec3 shellShadowDebugColor(Surface s,uvec4 record,vec3 light) {
  if(!reliefShellPixel(record)||s.shell==0||(frame.reliefConfig.x&reliefFlagShellShadows)==0u)return vec3(0);
  ShellShadow r;
  if(!shellShadowMarch(s,record,light,r))return vec3(.25);
  if(r.reason==shellFailed)return vec3(.1,.2,.8);
  float fraction=clamp(float(r.steps)/float(max(r.stepBudget,1u)),0.,1.);
  return vec3(fraction,1-fraction,0)*(.4+.6*r.visibility);
}

// The debug views of a march: 20 steps over the budget (green few to red
// all), 21 prisms crossed (dark green none, yellow one to red maxPrisms),
// 22 the result (green hit, red boundary exit, yellow outer exit, magenta
// LIMIT, cyan SOLVE, black OFF, grey NO_DATA, blue DISTANCE fading to a
// quarter at four times maxDistance, orange FAILED). The counting views show
// the reasons before the march as the result view does.
vec3 shellDebugColor(uint view,ShellResult r) {
  vec3 c=vec3(0);
  if(r.reason==shellNoData)c=vec3(.25);
  else if(r.reason==shellDistance)
    c=vec3(.1,.2,.8)*mix(1.,.25,clamp((r.distance/max(frame.reliefShell.x,1e-3)-1)/3,0.,1.));
  else if(r.reason==shellFailed)c=vec3(1,.5,0);
  else if(r.reason==shellHit)c=vec3(.1,.85,.1);
  else if(r.reason==shellBoundaryExit)c=vec3(1,.05,.05);
  else if(r.reason==shellOuter)c=vec3(1,.9,0);
  else if(r.reason==shellLimit)c=vec3(1,0,1);
  else if(r.reason==shellNoSolve)c=vec3(0,.9,.9);
  if(view==22u||r.reason<shellHit)return c;
  if(view==20u) {
    float fraction=clamp(float(r.steps)/float(max(r.stepBudget,1u)),0.,1.);
    return vec3(fraction,1-fraction,0);
  }
  if(r.crossings==0u)return vec3(.05,.35,.05);
  float fraction=clamp(float(r.crossings)/float(max(shellMaxPrisms(),1u)),0.,1.);
  return vec3(1,1-fraction,0);
}
// Debug view 19 (Shell Edges) at barycentrics bary of triangle `triangle`
// (world corners p0..p2), lines lineWidth wide: mid grey, no shell data;
// light grey with dark lines, edges welded to a neighbour sharing its
// vertices; green, welded across split vertices (hard edges, UV seams);
// boundaries red (open), orange (non-manifold), blue (flipped winding),
// yellow (degenerate direction); corner dots yellow (degenerate direction)
// or magenta (not welded); purple, data that does not match the triangle.
vec3 shellDebugEdges(Surface s,uint triangle,vec3 bary,vec3 p0,vec3 p1,vec3 p2,float lineWidth) {
  if(s.shell==0)return vec3(.25);
  ShellData d=shellData(s,triangle);
  if(!d.valid)return vec3(.5,0,.6);
  vec3 p[3]=vec3[3](p0,p1,p2);
  uint vertices[3];
  [[unroll]] for(uint k=0u;k<3u;++k)vertices[k]=s.indices.i[triangle*3u+k];
  float doubleArea=length(cross(p1-p0,p2-p0));
  lineWidth=max(lineWidth,1e-6);
  vec3 color=vec3(.7);
  float nearest=1e30;
  [[unroll]] for(uint e=0u;e<3u;++e) {
    float edgeLength=length(p[(e+2u)%3u]-p[(e+1u)%3u]);
    float distance=edgeLength>0?bary[e]*doubleArea/edgeLength:0.;
    if(distance>=lineWidth||distance>=nearest)continue;
    nearest=distance;
    uint word=shellNeighbour(d,triangle,e);
    if(shellBoundary(word)) {
      color=word==shellNeighbourNonManifold?vec3(1,.5,0):word==shellNeighbourFlipped?vec3(.2,.4,1):
            word==shellNeighbourDegenerate?vec3(1,.9,0):vec3(1,.05,.05);
      continue;
    }
    uint neighbour=word&shellNeighbourMask,slot=word>>30;
    // The neighbour runs along the edge the other way.
    bool shares=s.indices.i[neighbour*3u+(slot+2u)%3u]==vertices[(e+1u)%3u]&&
                s.indices.i[neighbour*3u+(slot+1u)%3u]==vertices[(e+2u)%3u];
    color=shares?vec3(.3):vec3(.05,.9,.05);
  }
  [[unroll]] for(uint k=0u;k<3u;++k) {
    float extent=max(min(length(p[(k+1u)%3u]-p[k]),length(p[(k+2u)%3u]-p[k])),1e-6);
    if((1-bary[k])*extent>=3*lineWidth)continue;
    uint flags=shellVertexWords(d,vertices[k]).y;
    if((flags&shellVertexUnwelded)!=0u)color=vec3(1,0,1);
    else if((flags&shellVertexDegenerate)!=0u)color=vec3(1,.9,0);
  }
  return color;
}
#endif
