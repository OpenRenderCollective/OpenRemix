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
  vec4 area;   // the part of the window its rays start over (angles, causticTrace): corner, size
  uvec4 rays;  // the first one's index, across, down; the colour they stand for (3: all), 4 those it reflects, 8 where it first meets them
  uvec4 range; // first surface, surfaces
};
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer CausticCasters { CausticCaster data[]; };
layout(buffer_reference,std430,buffer_reference_align=16) readonly buffer CausticFrame {
  uvec4 counts;  // casters, rays, flags (1 the sun is reflected), the most pixels a landing visits
  vec4 u,v;      // across the sun's light; w: the window's centre along them
  vec4 window;   // how near its middle is dense, its half side, dispersion, a pixel's size over the camera's w
  uint64_t casters,landings,receivers,light;
  uint64_t cells; // CausticCells, for mirrors
};
layout(buffer_reference,std430,buffer_reference_align=4) buffer CausticLight { uint data[]; }; // a pixel: red, green, blue, fixed point
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticReceivers { uvec4 data[]; }; // position (x all ones: none), normal (its lowest bit: not on the pixel's line of sight)
const float causticLightUnit=2048;
// The same light by place, for the pixels that see it in a mirror, where no
// landing can be projected to: squares of a surface five to ten pixels wide as
// the camera sees them straight, in a hash table of this frame alone.
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticCells { uvec4 data[]; }; // key (0: free), light in fixed point
const uint causticCellCount=1u<<18;
uint causticHash(uint x) { x^=x>>16;x*=0x7feb352du;x^=x>>15;x*=0x846ca68bu;return x^(x>>16); }
// What a pixel spans at p.
float causticPixelSize(vec3 p) { return CausticFrame(frame.causticMap).window.w*max(abs((frame.camera*vec4(p,1)).w),1e-6); }
// The square p is in, on a surface with that face normal: its key, and the light's unit there.
uint causticCell(vec3 p,vec3 n,out float area) {
  vec3 a=abs(n);
  uint axis=a.x>a.y&&a.x>a.z?0u:a.y>a.z?1u:2u;
  // (By the distance: beside the camera nothing is ahead of it, yet a mirror shows what is there.)
  float turned=length(vec3(frame.camera[0].w,frame.camera[1].w,frame.camera[2].w))*distance(p,frame.eye.xyz);
  float pixel=CausticFrame(frame.causticMap).window.w*max(abs((frame.camera*vec4(p,1)).w),turned);
  float level=floor(log2(max(10*pixel,1e-6))),size=exp2(level);
  area=size*size/a[axis];
  // (Moved off the surface a little: one along a boundary is not split by rounding.)
  vec3 q=(p+.37*size*sign(n[axis])*vec3(equal(uvec3(axis),uvec3(0u,1u,2u))))/size;
  ivec3 i=ivec3(floor(q*mix(vec3(1),vec3(.25),equal(uvec3(axis),uvec3(0u,1u,2u)))));
  uint key=causticHash(uint(i.x)+causticHash(uint(i.y)+causticHash(uint(i.z)+causticHash(axis*2u+uint(n[axis]>0)+uint(int(level)+64)*8u))));
  return key==0u?1u:key;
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
