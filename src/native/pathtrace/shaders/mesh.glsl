// A mesh as pathtrace/vertex_packing.h lays it out for the shaders. Positions
// are the structure builds' own input, three floats a vertex; the rest is a
// MeshVertex a vertex. Index lists (triangle maps too) have 16-bit entries
// where bit 0 of their address is set, else 32-bit ones.
struct MeshVertex { vec2 uv; uint normal; uint color; };
layout(buffer_reference, std430, buffer_reference_align=16) readonly buffer MeshVertices { MeshVertex v[]; };
layout(buffer_reference, std430, buffer_reference_align=4) readonly buffer MeshPositions { float f[]; };
layout(buffer_reference, std430, buffer_reference_align=4) readonly buffer MeshIndices { uint i[]; };
// Octahedral, 16 bits a component; 0x80008000: no normal (zero).
uint packMeshNormal(vec3 n) {
  float sum=abs(n.x)+abs(n.y)+abs(n.z);
  if(!(sum>1e-12))return 0x80008000u;
  n/=sum;
  if(n.z<0)n.xy=(1-abs(n.yx))*vec2(n.x<0?-1:1,n.y<0?-1:1);
  return packSnorm2x16(n.xy);
}
vec3 unpackMeshNormal(uint bits) {
  if(bits==0x80008000u)return vec3(0);
  vec2 e=unpackSnorm2x16(bits);
  vec3 n=vec3(e,1-abs(e.x)-abs(e.y));
  float under=max(-n.z,0);
  n.xy+=vec2(n.x<0?under:-under,n.y<0?under:-under);
  return normalize(n);
}
uint meshIndex(uint64_t indices,uint i) {
  uint narrow=uint(indices)&1u;
  uint word=MeshIndices(indices-uint64_t(narrow)).i[i>>narrow];
  return narrow==0u?word:(word>>((i&1u)<<4))&0xffffu;
}
vec3 meshPosition(uint64_t positions,uint vertex) {
  MeshPositions p=MeshPositions(positions);
  return vec3(p.f[vertex*3u],p.f[vertex*3u+1u],p.f[vertex*3u+2u]);
}
