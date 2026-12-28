// Waves on the water near the camera (water.cpp, water.comp): what the rest of
// the tracer reads of them. For each body of water, four square windows of
// cells follow the camera, each with cells four times as large as the one
// before; each holds the waves its cells can carry, and their sum is the
// surface. Cells keep their place in the buffer as the windows move (a cell's
// world coordinate modulo the window's side). Heights are in metres; places
// are along the plane's two axes.
//
// A mesh around the camera (scene/water.h) rises and falls with the waves
// (vertex-skin.comp). Where it is shown it takes the flat surface's place:
// the camera's rays test which of the two is there (waterShows). Every other
// ray passes the mesh (cameraOnlyInstanceMask) and meets the flat surface,
// shaded with the waves all the same (waterNormal, waterCrossed).
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterField {
  uint64_t next; // the next body's (0: none)
  float height,tolerance; // of the plane, and how far from it a hit is the flat surface's (world units)
  vec4 cells; // the windows' cell sizes (world units)
  ivec4 windows[2],previousWindows[2]; // their first cells, two each
  vec4 body; // whoever holds the camera: place (world units), depth below the surface, radius (metres)
  vec4 motion; // step (s), damping (1/s), how strongly things disturb the water, metres per world unit
  uvec4 config; // impulses, the up axis, 1: every cell is new, frame
  vec4 mesh; // its centre, half its side (world units); 1: shown
  vec4 mask; // the coverage's first corner, its cell (world units)
  vec4 uvAxes[2]; // texture coordinates: x a + y b + c; how much foam, how much spray
  vec4 impulses[8]; // place, radius (world units), strength (m/s)
  float kernel[52]; // the waves' vertical derivative: a quadrant of 7 x 7
  vec4 shore; // waves on beaches: height offshore (metres; 0: none), clock (s), seconds between two, metres from the shore they rise in
  uvec4 ground; // 1: beaches are on the host's terrain alone
};
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterCells { uint data[]; };
const uint waterLevels=4u,waterMaskBytes=1024u,waterHeaderBytes=4096u,waterMaskSide=128u;
uint waterSide(uint level) { return level==0u?1024u:512u; }
// A window's words: six a cell (slope, height and foam as the tracer reads them;
// the simulation's height, speed, what is in the water twice), then one for
// each 8 x 8 tile, how many frames it stays awake (low byte), and 256 while it
// holds a shore's waves or foam (0: level and still).
WaterCells waterCells(uint64_t field,uint level) {
  return WaterCells(field+waterHeaderBytes+(level==0u?0ul:25231360ul+uint64_t(level-1u)*6307840ul));
}
uint waterTile(ivec2 cell,uint side) {
  uvec2 t=(uvec2(cell)&(side-1u))>>3;
  return side*side*6u+t.y*(side>>3)+t.x;
}
ivec2 waterWindow(ivec4 windows[2],uint level) {
  ivec4 pair=windows[level>>1];
  return (level&1u)==0u?pair.xy:pair.zw;
}
vec2 waterPlaneAxes(vec3 p,uint up) { return up==2u?p.xy:up==1u?p.xz:p.yz; }
// The spray, after the simulation's lists (water.comp): drops in the air.
const uint waterDrops=8192u,waterThrows=1024u;
struct WaterDrop { vec4 place; vec4 motion; }; // place, seconds left; velocity (world units/s), radius (world units; 0: none)
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterSpray {
  uvec4 state; // the next drop to reuse, how many throws this frame
  vec4 throws[waterThrows]; // place, how hard, spread (world units)
  WaterDrop drops[waterDrops];
};
WaterSpray waterSpray(uint64_t field) { return WaterSpray(field+44503232ul); }
const uint64_t waterShoreAt=44781776ul; // the shores (water.comp ShoreWords)
#if defined(INDIRECT_PASS) || defined(SHARC_UPDATE_PASS) || defined(ORCA_SPARSE_PASS)
// The surface at a place: its slope along the two axes, and its height, from
// the windows `first` on. The bounce passes leave out the foam.
vec3 waterWave(WaterField field,vec2 place,uint first) {
  vec3 wave=vec3(0);
  [[dont_unroll]] for(uint level=first;level<waterLevels;++level) {
    uint n=waterSide(level);
    vec2 at=place/field.cells[level]-.5;
    ivec2 cell=ivec2(floor(at)),corner=waterWindow(field.windows,level);
    ivec2 edge=min(cell-corner,corner+int(n)-2-cell);
    float inside=float(min(edge.x,edge.y));
    if(inside<=1)continue;
    WaterCells cells=waterCells(uint64_t(field),level);
    if((cells.data[waterTile(cell,n)]|cells.data[waterTile(cell+1,n)])==0u)continue;
    vec2 part=at-vec2(cell);
    vec3 sum=vec3(0);
    [[dont_unroll]] for(int i=0;i<4;++i) {
      ivec2 step=ivec2(i&1,i>>1);
      uvec2 c=uvec2(cell+step)&(n-1u);
      uint index=(c.y*n+c.x)*2u;
      vec2 w=mix(1-part,part,vec2(step));
      sum+=vec3(unpackHalf2x16(cells.data[index]),unpackHalf2x16(cells.data[index+1u]).x)*w.x*w.y;
    }
    wave+=sum*min(inside*.05,1);
  }
  return wave;
}
#else
// The surface at a place: its slope along the two axes, its height, and the
// foam on it (0 to 1), from the windows `first` on.
vec4 waterSample(WaterField field,vec2 place,uint first) {
  vec3 wave=vec3(0);
  float clear=1;
  [[dont_unroll]] for(uint level=first;level<waterLevels;++level) {
    uint n=waterSide(level);
    vec2 at=place/field.cells[level]-.5;
    ivec2 cell=ivec2(floor(at)),corner=waterWindow(field.windows,level);
    ivec2 edge=min(cell-corner,corner+int(n)-2-cell);
    float inside=float(min(edge.x,edge.y));
    if(inside<=1)continue;
    WaterCells cells=waterCells(uint64_t(field),level);
    if((cells.data[waterTile(cell,n)]|cells.data[waterTile(cell+1,n)])==0u)continue;
    vec2 part=at-vec2(cell);
    vec4 sum=vec4(0);
    [[dont_unroll]] for(int i=0;i<4;++i) {
      ivec2 step=ivec2(i&1,i>>1);
      uvec2 c=uvec2(cell+step)&(n-1u);
      uint index=(c.y*n+c.x)*2u;
      vec2 w=mix(1-part,part,vec2(step));
      sum+=vec4(unpackHalf2x16(cells.data[index]),unpackHalf2x16(cells.data[index+1u]))*w.x*w.y;
    }
    sum*=min(inside*.05,1);
    wave+=sum.xyz;
    clear*=1-clamp(sum.w,0.,1.);
  }
  return vec4(wave,1-clear);
}
vec3 waterWave(WaterField field,vec2 place,uint first) { return waterSample(field,place,first).xyz; }
#endif
bool waterCovered(WaterField field,ivec2 cell) {
  if(any(lessThan(cell,ivec2(0)))||any(greaterThanEqual(cell,ivec2(waterMaskSide))))return false;
  uint bit=uint(cell.y)*waterMaskSide+uint(cell.x);
  return (WaterCells(uint64_t(field)+waterMaskBytes).data[bit>>5]>>(bit&31u)&1u)!=0u;
}
#ifndef WATER_FIELD_ONLY
bool waterSurface(Surface s) { return (s.pbrTextures.w&16u)!=0u; }
bool waterMesh(Surface s) { return s.shellReserved!=0ul; }
// The body of water a hit at p on surface s belongs to.
bool waterAt(Surface s,vec3 p,out WaterField field) {
  field=WaterField(frame.waterField);
  if(!waterSurface(s))return false;
  [[dont_unroll]] for(uint i=0u;i<4u&&uint64_t(field)!=0ul;++i) {
    if(abs(p[field.config.y]-field.height)<(waterMesh(s)?2/field.motion.w:field.tolerance))return true;
    field=WaterField(field.next);
  }
  return false;
}
// Whether a candidate on water is there: the mesh where it stands in for the
// flat surface, the flat surface elsewhere.
// (gbuffer.frag asks the same of its fragments.)
bool waterShowsAt(Surface s,vec3 p) {
  bool mesh=waterMesh(s);
  WaterField field;
  if(frame.waterField==0ul||!waterAt(s,p,field))return !mesh;
  vec2 place=waterPlaneAxes(p,field.config.y),from=abs(place-field.mesh.xy);
  bool here=field.mesh.w!=0&&max(from.x,from.y)<field.mesh.z&&
            waterCovered(field,ivec2(floor((place-field.mask.xy)/field.mask.z)));
  return mesh==here;
}
bool waterShows(Surface s,uint triangle,vec2 bary) {
  if(frame.waterField==0ul)return !waterMesh(s);
  uint base=triangle*3u;
  vec3 p=s.vertices.v[s.indices.i[base]].position.xyz*(1-bary.x-bary.y)+
         s.vertices.v[s.indices.i[base+1u]].position.xyz*bary.x+s.vertices.v[s.indices.i[base+2u]].position.xyz*bary.y;
  return waterShowsAt(s,(s.model*vec4(p,1)).xyz);
}
// Whether a ray from `origin` that meets the flat surface s crosses the water:
// not where it starts between the two, in a trough or a crest, on the side of
// the waves it is going to (as from the mesh itself).
bool waterCrossed(Surface s,vec3 origin,bool upward) {
  if(frame.waterField==0ul)return true;
  WaterField field=WaterField(frame.waterField);
  vec3 low=(s.model*vec4(s.vertices.v[s.indices.i[0]].position.xyz,1)).xyz;
  if(!waterAt(s,low,field))return true;
  float height=(origin[field.config.y]-field.height)*field.motion.w;
  if(abs(height)>.8||upward!=(height<0))return true;
  float wave=waterWave(field,waterPlaneAxes(origin,field.config.y),0u).z,near=.01+.25*abs(wave);
  return upward?height<wave-near:height>wave+near;
}
// A water surface's normal with its waves. n: its normal map's, on wo's side.
vec3 waterNormal(Surface s,vec3 p,vec3 n,vec3 wo) {
  WaterField field;
  if(frame.waterField==0ul||!waterAt(s,p,field))return n;
  uint up=field.config.y;
  vec2 place=waterPlaneAxes(p,up);
  vec3 wave=waterWave(field,place,0u);
  if(!waterMesh(s)&&wave.z!=0) {
    // On the flat surface: the view ray would meet a crest before it, and a trough after.
    float rise=wo[up];
    wave=waterWave(field,place+waterPlaneAxes(wo,up)*wave.z/(field.motion.w*(rise<0?min(rise,-.2):max(rise,.2))),0u);
  }
  if(wave==vec3(0))return n;
  float side=n[up]<0?-1:1;
  vec2 slope=waterPlaneAxes(n,up)/max(abs(n[up]),.05)*side-wave.xy;
  vec3 bent=up==2u?vec3(slope,1):up==1u?vec3(slope.x,1,slope.y):vec3(1,slope);
  bent=normalize(bent)*side;
  return dot(bent,wo)>1e-3?bent:n;
}
#if !defined(INDIRECT_PASS) && !defined(SHARC_UPDATE_PASS) && !defined(ORCA_SPARSE_PASS)
// Foam: as it thins it opens into a lace of bubbles, its cells ever wider.
vec2 foamPoint(ivec2 c) {
  uvec2 v=uvec2(c)*1664525u+1013904223u;
  v.x+=v.y*1664525u;v.y+=v.x*1664525u;v^=v>>16u;v.x+=v.y*1664525u;v.y+=v.x*1664525u;v^=v>>16u;
  return vec2(v&0xffffu)/65535.;
}
// 0 on the walls between bubbles, towards 1 in the middle of the wide ones.
float foamCells(vec2 p) {
  ivec2 c=ivec2(floor(p));
  float a=9,b=9;
  [[dont_unroll]] for(int i=0;i<9;++i) {
    ivec2 at=c+ivec2(i%3-1,i/3-1);
    vec2 d=vec2(at)+foamPoint(at)-p;
    float r=dot(d,d);
    if(r<a){b=a;a=r;}else b=min(b,r);
  }
  return min((sqrt(b)-sqrt(a))*1.6,1);
}
// A smooth, wandering offset, -.5 to .5.
vec2 foamDrift(vec2 p) {
  ivec2 c=ivec2(floor(p));
  vec2 f=p-vec2(c);f=f*f*(3-2*f);
  return mix(mix(foamPoint(c),foamPoint(c+ivec2(1,0)),f.x),mix(foamPoint(c+ivec2(0,1)),foamPoint(c+1),f.x),f.y)-.5;
}
// The foam at p on a water surface: how white it is (0: none there), and how
// its bubbles tilt the normal. distance: the ray's, chance: 0 to 1.
bool waterFoam(Surface s,vec3 p,float distance,float chance,out float white,out vec2 tilt) {
  white=0;tilt=vec2(0);
  WaterField field;
  if(frame.waterField==0ul||!waterSurface(s)||!waterAt(s,p,field)||field.uvAxes[0].w<=0)return false;
  vec2 place=waterPlaneAxes(p,field.config.y);
  vec4 wave=waterSample(field,place,0u);
  float amount=clamp(wave.w*field.uvAxes[0].w,0.,1.);
  if(amount<.02)return false;
  // The waves rock it; currents of many sizes draw its cells out.
  vec2 m=place*field.motion.w+wave.xy*.12;
  vec2 large=foamDrift(m*.9),small=foamDrift(m*3.7+31.);
  m+=large*.45+small*.1;
  // Thick here, thin there.
  amount*=mix(.45,1.1,smoothstep(-.35,.45,foamDrift(m*.55+7.).x+small.y*.35));
  float wide=foamCells(m*2.3),middle=foamCells(m*6.9+17.3),fine=foamCells(m*23.+5.1);
  float lace=wide*.42+middle*.36+fine*.22;
  // Thin foam keeps to the walls between bubbles, and is thin there too: a
  // share of the samples. Far off a pixel holds many bubbles: likewise.
  float edge=amount*(.5+.35*amount);
  float cover=clamp((edge-lace)*14,0.,1.)*mix(.6,1.,smoothstep(.08,.4,amount));
  cover=mix(cover,edge*edge*1.1,smoothstep(12.,45.,distance*field.motion.w));
  if(chance>=cover)return false;
  white=mix(.6,.88,clamp((edge-lace)*2+amount*.4,0.,1.));
  tilt=(vec2(middle,fine)-.4)*.35;
  return true;
}
#endif
#if !defined(INDIRECT_PASS) && !defined(SHARC_UPDATE_PASS) && !defined(ORCA_SPARSE_PASS)
// How wet the waves on a beach have left the ground at p, whose normal is n:
// how much darker it is, and how much of a film still shines on it (0 to 1).
vec2 waterWet(vec3 p,vec3 n) {
  WaterField field=WaterField(frame.waterField);
  [[dont_unroll]] for(uint i=0u;i<4u&&uint64_t(field)!=0ul;++i) {
    uint up=field.config.y;
    float height=(p[up]-field.height)*field.motion.w;
    if(field.shore.x>0&&height>-.3&&height<1.5&&abs(n[up])>.4) {
      const uint side=512u; // window 2's
      vec2 at=waterPlaneAxes(p,up)/field.cells[2]-.5;
      ivec2 cell=ivec2(floor(at)),corner=waterWindow(field.windows,2u);
      if(all(greaterThanEqual(cell,corner))&&all(lessThan(cell+1,corner+int(side)))) {
        WaterCells lines=WaterCells(uint64_t(field)+waterShoreAt+3145728ul);
        vec2 part=at-vec2(cell);
        float line=0;
        [[dont_unroll]] for(int j=0;j<4;++j) {
          ivec2 step=ivec2(j&1,j>>1);
          uvec2 c=uvec2(cell+step)&(side-1u);
          vec2 w=mix(1-part,part,vec2(step));
          line+=uintBitsToFloat(lines.data[c.y*side+c.x])*w.x*w.y;
        }
        float below=line-height;
        if(below>0)return vec2(smoothstep(0.,.05,below),smoothstep(.04,.13,below))*smoothstep(-.3,-.02,height);
      }
    }
    field=WaterField(field.next);
  }
  return vec2(0);
}
// Its colour, roughness and normal then (flat: its geometric normal, on the
// same side).
void waterWetten(vec2 wet,vec3 flat_,inout vec3 color,inout float rough,inout vec3 n) {
  // (No film stands on plants.)
  wet.y*=1-smoothstep(1.02,1.25,color.g/max(max(color.r,color.b),1e-4));
  color*=mix(vec3(1),vec3(.5,.47,.44),wet.x);
  rough=mix(rough,min(rough,.22),wet.y);
  n=normalize(mix(n,flat_,.75*wet.y));
}
#endif
// How the waves gather light passing at p onto what lies `depth` world units
// behind the surface (visibility.glsl causticTint, whose bending this is).
float waterCaustic(Surface s,vec3 p,float depth) {
  WaterField field;
  if((uint(frame.caustics)&255u)==0u||frame.waterField==0ul||!waterAt(s,p,field))return 1;
  vec2 place=waterPlaneAxes(p,field.config.y);
  float cell=field.cells.x*2,strength=float(uint(frame.caustics)&255u)/255;
  vec2 slope[3];
#if defined(INDIRECT_PASS) || defined(SHARC_UPDATE_PASS) || defined(ORCA_SPARSE_PASS)
  // (Every shadow ray of a bounce holds this code: without the foam.)
  const float shade=1;
  [[dont_unroll]] for(int i=0;i<3;++i)
    slope[i]=waterWave(field,place+vec2(i==1?cell:0,i==2?cell:0),0u).xy;
#else
  // Foam shades what lies below.
  float shade=1;
  [[dont_unroll]] for(int i=0;i<3;++i) {
    vec4 wave=waterSample(field,place+vec2(i==1?cell:0,i==2?cell:0),0u);
    slope[i]=wave.xy;
    if(i==0)shade=1-.7*min(wave.w*field.uvAxes[0].w,1.);
  }
#endif
  float bend=min(depth,2/field.motion.w)*.25*strength*2.5/cell;
  mat2 stretch=mat2(1)-bend*mat2(slope[1]-slope[0],slope[2]-slope[0]);
  return clamp(1/max(abs(determinant(stretch)),1e-3),1-strength,4.)*shade;
}
#endif
