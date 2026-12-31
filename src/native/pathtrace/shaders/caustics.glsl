// The light of the sun that glass and water bend and metal and glass reflect
// (caustics.cpp). A path from the camera all but never finds the small sun
// through them, so these paths start at the sun: each frame a grid of rays goes
// out over every such body (a caster), and where one lands it lights the pixels
// that see that place (caustic_trace.glsl). Nothing is kept between frames.
//
// Two bits of a surface say what it does to the sun, from its material and
// shape alone (frame_tables.h): it bends it (state.w bit 11), or its reflections
// of it are traced (bit 31). What the rays bring, the other estimators leave:
// a surface that bends the sun blocks the shadow rays toward it, and a path that
// left a surface diffusely takes no reflection of the sun off a caster.
const uint causticRefracts=2048u,causticReflects=0x80000000u;
struct CausticCaster {
  vec4 center; // its bounding sphere
  vec4 area;   // the tile of the window its rays start over, from the window's centre: corner, size
  uvec4 rays;  // the first one's index, how many a side, log2 of their spacing (float bits), what they do (caustics_policy.h causticMirrored...)
  uvec4 range; // first surface, surfaces, the tile's own number, detail (float bits: causticSpacing)
};
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer CausticCasters { CausticCaster data[]; };
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer CausticFrame {
  uvec4 counts;  // casters, rays, flags (1 the sun is reflected), the most pixels a landing visits
  vec4 u,v;      // across the sun's light; w: the window's centre along them
  vec4 window;   // a metre, its half side, dispersion, a pixel's size over the camera's w
  uint64_t casters,landings,receivers,light;
  uint64_t cells,reserved; // CausticCells, for mirrors
  vec4 planes[5]; // of the view, facing in
};
layout(buffer_reference,std430,buffer_reference_align=4) buffer CausticLight { uint data[]; }; // a pixel: red, green, blue, fixed point
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticReceivers { uvec4 data[]; }; // position (x all ones: none), normal (its lowest bit: not on the pixel's line of sight)
// The light is gathered in pictures each half the size of the one before, from
// the view's, by how wide a landing is (causticMerge).
const uint causticLevels=8u;
uint causticLevelSide(uint level) { return 1u<<level; }
uvec2 causticLevelSize(uint level) { return (frame.target.xy+causticLevelSide(level)-1u)/causticLevelSide(level); }
uint causticTexel(uint level,uvec2 texel) {
  uint first=0u;
  for(uint i=0u;i<level;++i){uvec2 size=causticLevelSize(i);first+=size.x*size.y;}
  return first+texel.x+texel.y*causticLevelSize(level).x;
}
// What a texel shows: its middle pixel's.
uvec4 causticReceiver(CausticFrame c,uint level,uvec2 texel) {
  uvec2 pixel=min(texel*causticLevelSide(level)+causticLevelSide(level)/2u,frame.target.xy-1u);
  return CausticReceivers(c.receivers).data[pixel.x+pixel.y*frame.target.x];
}
const float causticLightUnit=2048;
// The same light by place, for the pixels that see it in a mirror or through
// water or glass, to which no landing can be projected: squares of a surface
// three to six pixels wide as the camera sees them straight, and up to four
// sizes more for wide landings, in a hash table of this frame alone. After the last: whether
// any pixel looks there, the sizes and the smaller pictures that hold any light (bits).
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticCells { uvec4 data[]; }; // key (0: free), light in fixed point
const uint causticCellCount=1u<<20;
uint causticHash(uint x) { x^=x>>16;x*=0x7feb352du;x^=x>>15;x*=0x846ca68bu;return x^(x>>16); }
// What a pixel spans at p, were the camera turned to it: beside the camera
// nothing is ahead of it, yet a mirror shows what is there.
float causticPixelSize(vec3 p) {
  float turned=length(vec3(frame.camera[0].w,frame.camera[1].w,frame.camera[2].w))*distance(p,frame.eye.xyz);
  return CausticFrame(frame.causticMap).window.w*max(max(abs((frame.camera*vec4(p,1)).w),turned),1e-6);
}
// The plane of a surface the squares lie over: the axis it faces most.
struct CausticGrid { uint axis; vec3 n; ivec3 order; };
CausticGrid causticGrid(vec3 n) {
  vec3 a=abs(n);
  uint axis=a.x>a.y&&a.x>a.z?0u:a.y>a.z?1u:2u;
  return CausticGrid(axis,n,ivec3((axis+1u)%3u,(axis+2u)%3u,axis));
}
// The finest squares at p, their side a power of two.
int causticFinest(vec3 p) { return int(floor(log2(max(6*causticPixelSize(p),1e-6)))); }
// A square's middle, on the plane through p.
vec3 causticMiddle(CausticGrid g,vec3 p,ivec2 cell,float size) {
  vec3 m;
  m[g.order.x]=(float(cell.x)+.5)*size;m[g.order.y]=(float(cell.y)+.5)*size;
  m[g.axis]=p[g.axis]-((m[g.order.x]-p[g.order.x])*g.n[g.order.x]+(m[g.order.y]-p[g.order.y])*g.n[g.order.y])/g.n[g.axis];
  return m;
}
// Its key and its first slot, each by a hash of its own: a key alone is another
// square's a few times a frame, which showed as bright dots.
uvec2 causticKey(CausticGrid g,vec3 middle,ivec2 cell,int level) {
  // (Four sides deep, and moved off the surface: one along a boundary is not split by rounding.)
  int deep=int(floor((middle[g.axis]*exp2(-float(level))+(g.n[g.axis]>0?.37:-.37))*.25));
  uint key=causticHash(uint(cell.x)+causticHash(uint(cell.y)+causticHash(uint(deep)+causticHash(g.axis*2u+uint(g.n[g.axis]>0)+uint(level+64)*8u))));
  uint slot=causticHash(uint(cell.x)*0x9e3779b1u^uint(cell.y)*0x85ebca77u^uint(deep)*0xc2b2ae3du^uint(level+64)*0x27d4eb2fu^g.axis);
  return uvec2(key==0u?1u:key,slot&(causticCellCount-1u));
}
bool causticActive() { return frame.causticMap!=0; }
// The rays start in a window across the light around the camera: 1 inside, 0
// from its edge on. The sun passes glass outside as it passes any sheet.
float causticWindow(vec3 p) {
  if(!causticActive())return 0;
  CausticFrame c=CausticFrame(frame.causticMap);
  vec2 q=abs(vec2(dot(p,c.u.xyz)-c.u.w,dot(p,c.v.xyz)-c.v.w))/c.window.y;
  vec2 rim=1-smoothstep(vec2(.85),vec2(1),q);
  return rim.x*rim.y;
}
float causticFresnel(float cosine,float eta) {
  float sine2=(1-cosine*cosine)*eta*eta;
  if(sine2>=1)return 1;
  float t=sqrt(1-sine2),s=(eta*cosine-t)/(eta*cosine+t),p=(eta*t-cosine)/(eta*t+cosine);
  return .5*(s*s+p*p);
}
// The share of a surface's reflection of the sun the rays bring: up to a
// roughness past which it has no shape, and of what is no metal glass's alone.
float causticSmooth(float roughness) { return 1-smoothstep(.35,.55,roughness); }
float causticMetal(vec2 rm) { return smoothstep(.3,.7,rm.y)*causticSmooth(rm.x); }
// Blended layers such a ray (causticShadows) meets only because its mask has
// them for the glass's sake: it passes them as any shadow ray does.
bool causticUnseen(Surface s) { return causticShadows&&(s.relief.w&3u)==2u&&(frame.pathConfig.w&blendedInstanceMask)==0u; }
// What a surface a shadow ray toward the sun passes leaves of it, past its tint.
vec3 causticPassed(Surface s,vec3 p,float cosine) {
  if(!causticShadows||(s.state.w&(causticRefracts|causticReflects))==0u)return vec3(1);
  if((s.state.w&causticRefracts)!=0u)return vec3(1-causticWindow(p));
  // A single sheet of plain glass: both its faces' reflection. (Others' tint has it.)
  if((s.state.w&8u)!=0u)return vec3(1);
  float r=causticFresnel(clamp(cosine,0.,1.),1/1.5);
  return vec3((1-r)/(1+r));
}
// Set where a path that left a surface diffusely is lit.
bool causticDiffusePath=false;
