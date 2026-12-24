// The sun's light through glass bodies (caustics.cpp). A body that has a tile
// blocks the sun's shadow rays, and the light it refracts comes from the tile
// instead: the light a surface behind it takes over what the bare sun would
// give it (the gain, a factor on the sun's light and cosine, past one where
// the body focuses), with the depth along the sun it was found at.
struct CausticTile {
  vec4 center; // the body's; w: the tile's half side
  vec4 u,v;    // across the light; w: the body's radius, how round it is (1: a ball)
  uvec4 range; // first surface, surfaces (0: no tile), history and updates (16 bits each), body radius (float bits)
};
const uint causticTiles=16u;
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticMap {
  uvec4 counts; // tiles, traced ones, rays a side, texels a side
  uvec4 work;   // the traced ones
  uint64_t sums;
  float dispersion,reserved; // rtx.native.pathtrace.causticsDispersion
  ivec2 shifts[4]; // the traced tiles' light against what they held: its weight, that times how much deeper it lands
  CausticTile tiles[causticTiles];
  uint starts[causticTiles]; // the update each tile's history last began at
  uvec2 texels[]; // halves: the gain, the depth from the centre over the radius
};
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
  if(!causticShadows||frame.causticSuns==0u)return nearestBody;
  CausticMap map=CausticMap(frame.causticMap);
  for(uint left=frame.causticSuns;left!=0u;left&=left-1u)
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
      for(uint c=0u;c<3u;++c)light[c]=causticBall(a,b,x,dispersedIndex(ior,spread,c,only));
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
  if(frame.causticSuns==0u)return vec3(0);
  CausticMap map=CausticMap(frame.causticMap);
  vec3 sun=frame.lightDirection.xyz,gain=vec3(0);
  float cosine=clamp(abs(dot(n,sun)),.05,1.);
  for(uint left=frame.causticSuns;left!=0u;left&=left-1u) {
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
// Debug view 24: the bodies that have a tile, each its colour, and on what they
// light the sun they focus there over the bare sun's (white: four times).
vec3 causticDebug(Hit hit) {
  if(frame.causticMap==0)return vec3(0);
  CausticMap map=CausticMap(frame.causticMap);
  for(uint left=frame.causticSuns|frame.causticLenses;left!=0u;left&=left-1u) {
    uint i=uint(findLSB(left));
    if(uint(hit.surface)-map.tiles[i].range.x<map.tiles[i].range.y)return debugPalette(float(i+1u));
  }
  return causticGain(hit.p,hit.ng)*.25;
}
