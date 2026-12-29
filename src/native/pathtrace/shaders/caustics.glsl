// The sun's light through glass bodies (caustics.cpp). A body that has a tile
// blocks the sun's shadow rays, and the light it refracts comes from the tile
// instead: the light a surface behind it takes over what the bare sun would
// give it (the gain, a factor on the sun's light and cosine, past one where
// the body focuses), with the depth along the sun it was found at.
struct CausticTile {
  vec4 center; // the body's; w: the tile's half side
  vec4 u,v;    // across the light; w: the body's radius, how round it is (1: a ball; below 0 see causticMetalBody)
  uvec4 range; // first surface, surfaces (0: no tile), history and updates (16 bits each), body radius (float bits)
};
// Glass bodies have the first tiles. The others' texels are not across the sun
// but all directions from the body (causticOctahedron), as what it reflects may
// land anywhere. They are metal ones', single sheets' and flat panes' of glass,
// and those of the first tiles' bodies: these hold the light they bend past the
// tile across the sun too (a prism's colours).
const float causticMetalBody=-1,causticSheetBody=-2,causticPaneBody=-3,causticSolidBody=-4;
const uint causticGlassTiles=16u,causticTiles=24u,causticMirrorSize=512u;
uint causticGlass() { return frame.causticSuns&((1u<<causticGlassTiles)-1u); }
uint causticMirrors() { return frame.causticSuns>>causticGlassTiles; }
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticMap {
  uvec4 counts; // tiles, traced ones, rays a side, a glass body's texels a side
  uvec4 work;   // the traced ones
  uint64_t sums;
  float dispersion; // rtx.native.pathtrace.causticsDispersion
  uint mode;        // 1: glass reflects; from bit 8 on the filter's pass; from 16 on: the first tiles' bodies that are single sheets
  ivec2 shifts[4]; // the traced tiles' light against what they held: its weight, that times how much deeper it lands
  CausticTile tiles[causticTiles];
  uint starts[causticTiles]; // the update each tile's history last began at
  // Halves: the gain, the depth from the centre over the radius. After every
  // tile's, those of all directions as traced (causticTraced).
  uvec2 texels[];
};
uint causticSize(CausticMap map,uint tile) { return tile<causticGlassTiles?map.counts.w:causticMirrorSize; }
uint causticFirstTexel(CausticMap map,uint tile) {
  uint glass=map.counts.w*map.counts.w;
  return tile<causticGlassTiles?tile*glass:causticGlassTiles*glass+(tile-causticGlassTiles)*causticMirrorSize*causticMirrorSize;
}
// Set around the shadow rays of a point that takes the maps' light as well
// (causticGain): only those are blocked by the bodies the maps hold.
bool causticShadows=false;
const uint causticInstanceMask=7u; // static, dynamic and blended instances (tlas_policy.h)
// How far a ray goes to body i, up to limit (1e30: it misses). Shadow rays may
// leave blended layers out (skipBlendedSecondaryRays), so the bodies are looked
// for apart, by the rays through their spheres alone.
float causticBody(CausticMap map,uint i,vec3 origin,vec3 direction,float limit) {
  float found=1e30;
#ifndef SOFTWARE_RAY_QUERY
  uvec4 range=map.tiles[i].range;
  vec3 to=map.tiles[i].center.xyz-origin;
  float along=dot(to,direction),radius=uintBitsToFloat(range.w)*1.01;
  vec3 beside=to-along*direction;
  float chord=radius*radius-dot(beside,beside);
  if(chord<=0)return found;
  chord=sqrt(chord);
  float from=max(along-chord,0),end=min(along+chord,limit);
  if(end<=from)return found;
  for(uint k=1u;k<=2u;++k) {
    if((frame.target.z&k)==0u)continue;
    rayQueryEXT query;
    if(k==1u)rayQueryInitializeEXT(query,staticScene,gl_RayFlagsNoOpaqueEXT,causticInstanceMask,origin,from,direction,end);
    else rayQueryInitializeEXT(query,dynamicScene,gl_RayFlagsNoOpaqueEXT,causticInstanceMask,origin,from,direction,end);
    while(rayQueryProceedEXT(query)) {
      if(rayQueryGetIntersectionTypeEXT(query,false)!=gl_RayQueryCandidateIntersectionTriangleEXT)continue;
      uint surface=rayQueryGetIntersectionInstanceCustomIndexEXT(query,false)+rayQueryGetIntersectionGeometryIndexEXT(query,false);
      if(surface-range.x<range.y&&(surfaces[surface].state.w&8u)!=0u)rayQueryConfirmIntersectionEXT(query);
    }
    if(rayQueryGetIntersectionTypeEXT(query,true)!=gl_RayQueryCommittedIntersectionNoneEXT)
      end=found=rayQueryGetIntersectionTEXT(query,true);
  }
#endif
  return found;
}
// How far a shadow ray toward the sun goes to a body the maps hold.
float causticBlocker(vec3 origin,vec3 direction) {
  float nearestBody=1e30;
  if(!causticShadows||causticGlass()==0u)return nearestBody;
  CausticMap map=CausticMap(frame.causticMap);
  for(uint left=causticGlass();left!=0u;left&=left-1u)
    nearestBody=min(nearestBody,causticBody(map,uint(findLSB(left)),origin,direction,nearestBody));
  return nearestBody;
}
// The strength setting's default is the light as it is (.4: causticTint).
float causticStrength() { return float(uint(frame.caustics)&255u)/255*2.5; }
float causticFresnel(float cosine,float eta) {
  float sine2=(1-cosine*cosine)*eta*eta;
  if(sine2>=1)return 1;
  float t=sqrt(1-sine2),s=(eta*cosine-t)/(eta*cosine+t),p=(eta*t-cosine)/(eta*t+cosine);
  return .5*(s*s+p*p);
}
// The index's spread by wavelength (dispersedIndex): the material's own, or the
// setting's for one without (1: an index of 1.5 spread over an eighth).
float causticSpread(CausticMap map,Surface s,float ior) {
  return max(unpackHalf2x16(s.layers3.z).y,map.dispersion*(ior-1)*.25);
}
// Lamps through a body (rtx.native.pathtrace.causticsLamps). A ball bends each
// ray in the plane of the lamp, its centre and the ray by twice the difference
// of the angles it meets the glass at, so where every ray lands is known in
// closed form: the light at a point is that of the rays that land there, over
// the bare lamp's. Lengths over the ball's radius; a: lamp to centre, b: centre
// to the point's plane, x: the point off the axis.
float causticLands(float incidence,float a,float b,float ior) {
  float p=sin(incidence),angle=asin(p/a)-2*(incidence-asin(p/ior));
  return (p+b*sin(angle))/max(cos(angle),.05);
}
float causticBall(float a,float b,float x,float ior) {
  // Lamps are no points, and lenses not perfect: the brightest core is flat.
  x=max(x,.04);
  const int steps=8;const float last=1.5,h=.02;
  float light=0,before=0,start=0;
  for(int i=1;i<=steps;++i) {
    float t=last*float(i)/float(steps),lands=causticLands(t,a,b,ior);
    // On this side of the axis, and on the other (rays that crossed it).
    for(float side=-1;side<=1;side+=2) {
      float from=before-side*x,to=lands-side*x;
      if(from*to>0||from==to)continue;
      float root=clamp(mix(start,t,from/(from-to)),h,last);
      float low=causticLands(root-h,a,b,ior),high=causticLands(root+h,a,b,ior);
      float slope=(high-low)/(2*h);
      root=clamp(root-(.5*(low+high)-side*x)/(abs(slope)>.05?slope:slope<0?-.05:.05),max(start,h),t);
      float sine=sin(root)/a,through=1-causticFresnel(cos(root),1/ior);
      light+=through*through*sine*cos(root)/(a*sqrt(1-sine*sine)*x*max(abs(slope),.05));
    }
    before=lands;start=t;
  }
  float far=a+b,bare=1/sqrt(1+x*x/(far*far));
  return min(light*far*far/(bare*bare*bare),16);
}
// Set where a surface the camera sees is lit: bounces take lamps as if the
// bodies were not there, whose light is on the whole the same.
bool causticLamps=false;
vec3 causticLens(Hit hit,vec3 lamp) {
  vec3 passed=vec3(1);
#if !defined(WAVEFRONT_DEFER_SHADOWS) && !defined(SHARC_UPDATE_PASS) && !defined(INDIRECT_PASS)
  if(frame.causticLenses==0u||hit.blended)return passed;
  CausticMap map=CausticMap(frame.causticMap);
  vec3 ray=lamp-hit.p;float reach=length(ray);
  if(reach<=1e-6)return passed;
  ray/=reach;
  for(uint left=frame.causticLenses;left!=0u;left&=left-1u) {
    uint i=uint(findLSB(left));
    CausticTile tile=map.tiles[i];
    float radius=uintBitsToFloat(tile.range.w),along=dot(tile.center.xyz-hit.p,ray);
    vec3 beside=tile.center.xyz-hit.p-along*ray;
    float off=dot(beside,beside)/(radius*radius);
    if(off>=1||along<=0||along>=reach)continue;
    vec3 axis=tile.center.xyz-lamp;float a=length(axis)/radius;axis/=a*radius;
    if(a<=1.05)continue; // the lamp is in it
    const bool ball=tile.v.w>.97;
    if(ball) {
      if(distance(hit.p,tile.center.xyz)<radius)continue;
    } else if(causticBody(map,i,shadowOrigin(hit),ray,reach)>=1e30)continue;
    vec3 behind=hit.p-tile.center.xyz;
    float b=dot(behind,axis),x=length(behind-b*axis)/radius;b/=radius;
    Surface s=surfaces[tile.range.x];
    s.indices=s.traceIndices;
    vec4 color=albedo(s,0u,vec2(1./3));
    const bool sheet=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
    vec2 body=s.pbr.w!=0?unpackHalf2x16(floatBitsToUint(s.pbr.w)):vec2(1.5,0);
    float ior=sheet?SheetMaterials(frame.sheetMaterials).data[s.textureState.x].parameters.x:body.x;
    ior=clamp(ior>1?ior:1.5,1.01,3.);
    float spread=causticSpread(map,s,ior);
    vec3 light;
    if(spread>0) {
      vec3 only;
      for(uint c=0u;c<3u;++c)light[c]=causticBall(a,b,x,dispersedIndex(ior,spread,c,random(),only));
    } else light=vec3(causticBall(a,b,x,ior));
    // What is no ball shades by its outline, and focuses the less.
    light=mix(vec3(.85),light,tile.v.w);
    if(sheet){vec3 wall=sheetTransmission(s,color,0u,vec2(1./3),1,0);light*=wall*wall;}
    else if(body.y>0)light*=bodyTransmittance(color.rgb,2*radius*sqrt(1-off),body.y);
    passed*=light*causticStrength();
  }
#endif
  return passed;
}
// The maps' light at a point with normal n.
vec3 causticGain(vec3 p,vec3 n) {
  if(causticGlass()==0u)return vec3(0);
  CausticMap map=CausticMap(frame.causticMap);
  vec3 sun=frame.lightDirection.xyz,gain=vec3(0);
  float cosine=clamp(abs(dot(n,sun)),.05,1.);
  for(uint left=causticGlass();left!=0u;left&=left-1u) {
    uint i=uint(findLSB(left));
    CausticTile tile=map.tiles[i];
    vec3 d=p-tile.center.xyz;
    vec2 at=vec2(dot(d,tile.u.xyz),dot(d,tile.v.xyz))/tile.center.w;
    if(any(greaterThanEqual(abs(at),vec2(1))))continue;
    float radius=uintBitsToFloat(tile.range.w),depth=dot(d,sun)/radius;
    if(depth<-1)continue;
    // How far the surface's depth runs over the texels a sample spreads to.
    int size=int(map.counts.w);
    float slack=.06+6*tile.center.w/(radius*float(size))*sqrt(1-cosine*cosine)/cosine;
    vec2 texel=(at*.5+.5)*float(size)-.5,base=floor(texel),part=texel-base;
    for(int k=0;k<4;++k) {
      ivec2 q=ivec2(base)+ivec2(k&1,k>>1);
      if(any(lessThan(q,ivec2(0)))||any(greaterThanEqual(q,ivec2(size))))continue;
      uvec2 stored=map.texels[(i*uint(size)+uint(q.y))*uint(size)+uint(q.x)];
      vec2 rg=unpackHalf2x16(stored.x),bd=unpackHalf2x16(stored.y);
      float w=((k&1)!=0?part.x:1-part.x)*((k>>1)!=0?part.y:1-part.y);
      gain+=w*(1-smoothstep(slack,2*slack,abs(bd.y-depth)))*vec3(rg,bd.x);
    }
  }
  return gain*causticStrength();
}
// Directions as places on a square, -1 to 1 each way: the octahedron |x|+|y|+|z|=1
// unfolded. A texel of area a is seen under a solid angle of a over the cube of
// that point's distance from the centre.
vec2 causticOctahedron(vec3 d) {
  d/=abs(d.x)+abs(d.y)+abs(d.z);
  return d.z>=0?d.xy:(1-abs(d.yx))*vec2(d.x>=0?1:-1,d.y>=0?1:-1);
}
// A texel past the square's edge is one folded in from the same edge.
ivec2 causticFold(ivec2 q,int size) {
  if(q.x<0||q.x>=size)q=ivec2(q.x<0?-1-q.x:2*size-1-q.x,size-1-q.y);
  if(q.y<0||q.y>=size)q=ivec2(size-1-q.x,q.y<0?-1-q.y:2*size-1-q.y);
  return q;
}
// How much a material's reflection of the sun is the maps' to bring: a metal's,
// up to a roughness past which it has no shape.
float causticSmooth(float roughness) { return 1-smoothstep(.35,.55,roughness); }
float causticMetal(vec2 rm) { return smoothstep(.3,.7,rm.y)*causticSmooth(rm.x); }
// The light tile i's body reflects or bends to a point, over the bare sun's on a surface
// facing it, for one facing the body: it comes from about the body's centre.
vec3 causticMirrorGain(CausticMap map,uint i,vec3 p,vec3 n,out vec3 toBody) {
  CausticTile tile=map.tiles[i];
  float radius=uintBitsToFloat(tile.range.w);
  vec3 d=(p-tile.center.xyz)/radius;
  float far=length(d);
  toBody=-d/max(far,1e-6);
  float cosine=dot(n,toBody);
  if(far<.02||far>62||cosine<=0)return vec3(0);
  const int size=int(causticMirrorSize);
  float slack=far*(.04+12/float(size)*min(sqrt(1-min(cosine*cosine,1.))/max(cosine,.05),8.));
  vec2 texel=(causticOctahedron(d)*.5+.5)*float(size)-.5,base=floor(texel),part=texel-base;
  uint first=causticFirstTexel(map,i);
  vec3 gain=vec3(0);
  for(int k=0;k<4;++k) {
    ivec2 q=causticFold(ivec2(base)+ivec2(k&1,k>>1),size);
    uvec2 stored=map.texels[first+uint(q.y*size+q.x)];
    if(stored.x==0u&&(stored.y&0xffffu)==0u)continue;
    vec2 rg=unpackHalf2x16(stored.x),bd=unpackHalf2x16(stored.y);
    float w=((k&1)!=0?part.x:1-part.x)*((k>>1)!=0?part.y:1-part.y);
    gain+=w*(1-smoothstep(slack,2*slack,abs(bd.y-far)))*vec3(rg,bd.x);
  }
  return gain/(far*far)*causticStrength();
}
// The light of all such tiles on a surface, as its diffuse part sends it on.
vec3 causticMirrorLight(Hit hit) {
  CausticMap map=CausticMap(frame.causticMap);
  vec3 light=vec3(0);
  for(uint left=causticMirrors();left!=0u;left&=left-1u) {
    uint i=uint(findLSB(left))+causticGlassTiles;
    vec3 toBody,gain=causticMirrorGain(map,i,hit.p,hit.ng,toBody);
    float cosine=dot(hit.n,toBody);
    if(cosine<=0||all(equal(gain,vec3(0))))continue;
    vec3 diffuse,specular;materialLobes(hit,toBody,diffuse,specular);
    light+=diffuse*cosine*gain*cloudShadow(map.tiles[i].center.xyz);
  }
  return light*frame.lightRadiance.rgb;
}
// Set where a path that left a surface diffusely is lit.
bool causticDiffusePath=false;
// The share of a surface's reflection of the sun that its body's map brings.
float causticMirrorShare(Hit hit) {
  if(!hit.pbr||hit.surface<0)return 0;
  for(uint left=causticMirrors();left!=0u;left&=left-1u) {
    CausticTile tile=CausticMap(frame.causticMap).tiles[uint(findLSB(left))+causticGlassTiles];
    if(uint(hit.surface)-tile.range.x<tile.range.y)
      return tile.v.w==causticMetalBody?causticMetal(hit.rm):(CausticMap(frame.causticMap).mode&1u)!=0u?causticSmooth(hit.rm.x):0;
  }
  return 0;
}
// Debug view 24: the bodies that have a tile, each its colour, and on what they
// light the sun they focus there over the bare sun's (white: four times).
vec3 causticDebug(Hit hit) {
  if(frame.causticMap==0)return vec3(0);
  CausticMap map=CausticMap(frame.causticMap);
  for(uint left=frame.causticSuns|frame.causticLenses;left!=0u;left&=left-1u) {
    uint i=uint(findLSB(left));
    if(uint(hit.surface)-map.tiles[i].range.x<map.tiles[i].range.y)return debugPalette(float(i+1u));
  }
  vec3 gain=causticGain(hit.p,hit.ng);
  for(uint left=causticMirrors();left!=0u;left&=left-1u) {
    vec3 toBody,reflected=causticMirrorGain(map,uint(findLSB(left))+causticGlassTiles,hit.p,hit.ng,toBody);
    gain+=reflected*max(dot(hit.ng,toBody),0);
  }
  return gain*.25;
}
