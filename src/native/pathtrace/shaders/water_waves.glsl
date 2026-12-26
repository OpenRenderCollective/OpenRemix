// Waves on the water nearest the camera (water.cpp, water.comp): what the
// rest of the tracer reads of them. Two square windows of cells follow the
// camera, the first fine and near, the second four times as coarse and wide;
// each holds the waves its cells can carry, and their sum is the surface.
// Cells keep their place in the buffer as the windows move (a cell's world
// coordinate modulo the window's side). Heights are in metres.
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterField {
  vec4 plane; // the surface's height, how far from it a hit is the surface's (world units), cell size of each window (world units)
  ivec4 window; // each window's first cell (the plane's two axes)
  ivec4 previousWindow;
  vec4 body; // whoever holds the camera: place (the plane's axes, world units), depth below the surface, radius (metres)
  vec4 motion; // step (s), damping (1/s), how strongly things disturb the water, metres per world unit
  uvec4 config; // cells a side, impulses, the up axis, 1: every cell is new
  vec4 impulses[8]; // explosions: place, radius (world units), strength (m/s)
  float kernel[52]; // the waves' vertical derivative: a quadrant of 7 x 7
};
layout(buffer_reference,std430,buffer_reference_align=16) buffer WaterCells { uint data[]; };
const uint waterHeader=1024u; // bytes
WaterCells waterCells(uint level,uint cells) {
  return WaterCells(frame.waterField+waterHeader+uint64_t(level)*cells*cells*24ul);
}
vec2 waterPlaneAxes(vec3 p,uint up) { return up==2u?p.xy:up==1u?p.xz:p.yz; }
// The surface at a place on the plane: its slope along the two axes, height.
vec3 waterWave(WaterField field,vec2 place) {
  uint n=field.config.x;
  vec3 wave=vec3(0);
  [[dont_unroll]] for(uint level=0u;level<2u;++level) {
    vec2 at=place/(level==0u?field.plane.z:field.plane.w)-.5;
    ivec2 cell=ivec2(floor(at)),first=level==0u?field.window.xy:field.window.zw;
    ivec2 edge=min(cell-first,first+int(n)-2-cell);
    float inside=float(min(edge.x,edge.y));
    if(inside<=1)continue;
    vec2 part=at-vec2(cell);
    WaterCells cells=waterCells(level,n);
    vec3 sum=vec3(0);
    [[dont_unroll]] for(int i=0;i<4;++i) {
      ivec2 corner=ivec2(i&1,i>>1);
      uvec2 c=uvec2(cell+corner)&(n-1u);
      uint index=(c.y*n+c.x)*2u;
      vec2 w=mix(1-part,part,vec2(corner));
      sum+=vec3(unpackHalf2x16(cells.data[index]),uintBitsToFloat(cells.data[index+1u]))*w.x*w.y;
    }
    wave+=sum*min(inside*.05,1);
  }
  return wave;
}
bool waterAt(Surface s,vec3 p,out WaterField field) {
  field=WaterField(frame.waterField);
  if(frame.waterField==0ul||(s.pbrTextures.w&16u)==0u)return false;
  return abs(p[field.config.z]-field.plane.x)<field.plane.y;
}
// A water surface's normal with its waves. n: its normal map's, on wo's side.
vec3 waterNormal(Surface s,vec3 p,vec3 n,vec3 wo) {
  WaterField field;
  if(!waterAt(s,p,field))return n;
  uint up=field.config.z;
  vec2 place=waterPlaneAxes(p,up),along=waterPlaneAxes(wo,up);
  // The view ray meets a crest before the flat surface, and a trough after.
  float rise=wo[up];
  vec3 wave=waterWave(field,place);
  vec2 shift=along*wave.z/(field.motion.w*(rise<0?min(rise,-.2):max(rise,.2)));
  wave=waterWave(field,place+shift);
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
  if((uint(frame.caustics)&255u)==0u||!waterAt(s,p,field))return 1;
  vec2 place=waterPlaneAxes(p,field.config.z);
  float cell=field.plane.z,strength=float(uint(frame.caustics)&255u)/255;
  vec2 slope[3];
  [[dont_unroll]] for(int i=0;i<3;++i)
    slope[i]=waterWave(field,place+vec2(i==1?cell:0,i==2?cell:0)).xy;
  float bend=min(depth,2/field.motion.w)*.25*strength*2.5/cell;
  mat2 stretch=mat2(1)-bend*mat2(slope[1]-slope[0],slope[2]-slope[0]);
  return clamp(1/max(abs(determinant(stretch)),1e-3),1-strength,4.);
}
