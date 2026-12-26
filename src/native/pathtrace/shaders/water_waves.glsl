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
  vec4 uvAxes[2]; // texture coordinates: x a + y b + c
  vec4 impulses[8]; // place, radius (world units), strength (m/s)
  float kernel[52]; // the waves' vertical derivative: a quadrant of 7 x 7
};
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterCells { uint data[]; };
const uint waterLevels=4u,waterMaskBytes=1024u,waterHeaderBytes=4096u,waterMaskSide=128u;
uint waterSide(uint level) { return level==0u?1024u:512u; }
// A window's words: six a cell (slope and height as the tracer reads them;
// the simulation's height, speed, what is in the water twice), then one for
// each 8 x 8 tile, how many frames it stays awake (0: level and still).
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
// The surface at a place: its slope along the two axes, and its height, from
// the windows `first` on.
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
      sum+=vec3(unpackHalf2x16(cells.data[index]),uintBitsToFloat(cells.data[index+1u]))*w.x*w.y;
    }
    wave+=sum*min(inside*.05,1);
  }
  return wave;
}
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
// How the waves gather light passing at p onto what lies `depth` world units
// behind the surface (visibility.glsl causticTint, whose bending this is).
float waterCaustic(Surface s,vec3 p,float depth) {
  WaterField field;
  if((uint(frame.caustics)&255u)==0u||frame.waterField==0ul||!waterAt(s,p,field))return 1;
  vec2 place=waterPlaneAxes(p,field.config.y);
  float cell=field.cells.x*2,strength=float(uint(frame.caustics)&255u)/255;
  vec2 slope[3];
  [[dont_unroll]] for(int i=0;i<3;++i)
    slope[i]=waterWave(field,place+vec2(i==1?cell:0,i==2?cell:0),0u).xy;
  float bend=min(depth,2/field.motion.w)*.25*strength*2.5/cell;
  mat2 stretch=mat2(1)-bend*mat2(slope[1]-slope[0],slope[2]-slope[0]);
  return clamp(1/max(abs(determinant(stretch)),1e-3),1-strength,4.);
}
#endif
