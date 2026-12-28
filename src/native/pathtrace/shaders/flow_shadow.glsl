// The boxes of fire and smoke (flow_volume.glsl) as the rest of the tracer
// needs them: their bricks, and the shadow the smoke casts.
layout(buffer_reference,std430,buffer_reference_align=4) buffer FlowCells { uint data[]; };
uvec3 flowDims(uint box) { // bricks
  return uvec3(floatBitsToUint(frame.flowBoxes[box*5u].w),floatBitsToUint(frame.flowBoxes[box*5u+1u].w),
               floatBitsToUint(frame.flowBoxes[box*5u+2u].x));
}
// The map's word for a brick of a box: 0 far from anything, 1 empty beside
// one that is not, else which brick it is (flowBrickBase).
uint flowBrick(uint first,uvec3 n,ivec3 b) {
  return FlowCells(frame.flowCells).data[first+(uint(b.z)*n.y+uint(b.y))*n.x+uint(b.x)];
}
// Where a brick (a map's word past 1) starts, in the buffer that holds the
// bricks of the box of that map: its address is ahead of the map.
FlowCells flowBricks(uint first) {
  FlowCells maps=FlowCells(frame.flowCells);
  return FlowCells(uint64_t(maps.data[first-2u])|(uint64_t(maps.data[first-1u])<<32));
}
uint flowBrickBase(uint brick) { return 16u+(brick-2u)*516u; }
// The stretch [t0, t1] of a ray inside a box, within [0, far].
bool flowClip(uint box,vec3 origin,vec3 direction,float far,out float t0,out float t1) {
  vec3 lo=frame.flowBoxes[box*5u].xyz,hi=frame.flowBoxes[box*5u+1u].xyz;
  vec3 inv=1/(abs(direction)+1e-12)*sign(direction+1e-30);
  vec3 a=(lo-origin)*inv,b=(hi-origin)*inv;
  vec3 near3=min(a,b),far3=max(a,b);
  t0=max(max(near3.x,near3.y),max(near3.z,0));
  t1=min(min(far3.x,far3.y),min(far3.z,far));
  return t1>t0;
}
// Whether there is smoke or fire at p. A scene's walls hold it back: where it
// is lies on this side of them.
bool flowAt(vec3 p) {
  if(frame.flowCells==0)return false;
  for(uint b=0u;b<min(frame.flowConfig.x,8u);++b) {
    vec3 lo=frame.flowBoxes[b*5u].xyz,hi=frame.flowBoxes[b*5u+1u].xyz;
    if(any(lessThan(p,lo))||any(greaterThanEqual(p,hi)))continue;
    uvec3 n=flowDims(b);
    uint first=floatBitsToUint(frame.flowBoxes[b*5u+2u].y);
    ivec3 c=clamp(ivec3((p-lo)*float(n.x*8u)/(hi.x-lo.x)),ivec3(0),ivec3(n*8u)-1);
    uint brick=flowBrick(first,n,c>>3);
    if(brick<2u)continue;
    uvec3 l=uvec3(c&7);
    if((flowBricks(first).data[flowBrickBase(brick)+4u+((l.z<<6)|(l.y<<3)|l.x)]&0x3ffffu)!=0u)return true;
  }
  return false;
}
// The smoke's transmittance from p along direction: its shadow of the sun and
// the sky on the scene. Coarser than the camera's march (an integral hides
// what a picture shows), from a random start each pixel and frame.
float flowShadow(vec3 p,vec3 direction) {
  uint boxes=min(frame.flowConfig.x,8u);
  if(boxes==0u||frame.flowCells==0)return 1;
  float depth=0,jitter=-1; // depth: optical
  for(uint b=0u;b<boxes;++b) {
    float sigma=abs(frame.flowMedia[b].x)*uintBitsToFloat(frame.flowConfig.w);
    float t0,t1;
    if(!flowClip(b,p,direction,1e30,t0,t1))continue;
    if(jitter<0) {
      uvec3 u=floatBitsToUint(p);
      jitter=float(hash(u.x^hash(u.y^hash(u.z^frame.config.z)))>>8)*(1./16777216.);
    }
    vec3 lo=frame.flowBoxes[b*5u].xyz;
    uvec3 n=flowDims(b);
    uint first=floatBitsToUint(frame.flowBoxes[b*5u+2u].y);
    FlowCells cells=flowBricks(first);
    float cellSize=(frame.flowBoxes[b*5u+1u].x-lo.x)/float(n.x*8u);
    float dt=max(3*cellSize,(t1-t0)*(1./64.));
    vec3 perUnit=direction/cellSize,start=(p-lo)/cellSize,towards=step(vec3(0),direction)*8.;
    float t=t0+jitter*dt;
    for(uint i=0u;i<96u&&t<t1&&depth<6;++i) {
      vec3 q=start+perUnit*t;
      ivec3 c=clamp(ivec3(floor(q)),ivec3(0),ivec3(n*8u)-1);
      uint brick=flowBrick(first,n,c>>3);
      if(brick<2u) {
        // On to where the ray leaves the empty brick.
        vec3 leave=(vec3((c>>3)*8)+towards-q)/(perUnit+(1-abs(sign(perUnit)))*1e-12);
        leave=mix(leave,vec3(1e30),lessThan(abs(perUnit),vec3(1e-9)));
        t+=max(ceil(min(leave.x,min(leave.y,leave.z))/dt),1.)*dt;
        continue;
      }
      uvec3 l=uvec3(c&7);
      brick=flowBrickBase(brick);
      float root=float(cells.data[brick+4u+((l.z<<6)|(l.y<<3)|l.x)]&1023u)*(1./1023.);
      depth+=root*root*uintBitsToFloat(cells.data[brick+2u])*dt*sigma;
      t+=dt;
    }
  }
  return exp(-depth);
}
