// Physics effects (scene::FlowRender, remix_physics_ext.h): NVIDIA Flow's fire
// and smoke, marched by camera rays in the camera fog pass (cameraFogScatter).
// The simulation's grid arrives as at most eight boxes of dense cells
// (frame.flowBoxes, four vec4 a box), each cell two words (scene::FlowVolumeBox):
// a half2 of (smoke density, temperature) in Flow's units, and its light, all
// sampled trilinearly. Smoke absorbs and scatters: extinction
// frame.flowMedium.x per metre at density 1, albedo frame.flowMedium.yzw. The
// fire emits by its temperature (frame.flowEmission, radiance per metre of
// path). The light the smoke scatters was folded into its cells on the CPU
// (physics/flow_volume.cpp lightFlowVolume): the sun's and the sky's
// transmittance through the smoke and the fire's light. The scene's shadow
// on the sun: raster fog's sun map where it runs, else one ray a box. No
// traced medium is read, so the cost stays the march's alone.
layout(buffer_reference,std430,buffer_reference_align=8) buffer FlowCells { uvec2 data[]; };
uvec3 flowDims(uint box) {
  return uvec3(floatBitsToUint(frame.flowBoxes[box*4u].w),floatBitsToUint(frame.flowBoxes[box*4u+1u].w),
               floatBitsToUint(frame.flowBoxes[box*4u+2u].x));
}
// At p in a box, zero outside its cells: (smoke, temperature) and (sun
// transmittance, sky transmittance, fire light of the box's scale).
void flowSample(uint box,vec3 p,out vec2 st,out vec3 lit) {
  vec3 lo=frame.flowBoxes[box*4u].xyz,hi=frame.flowBoxes[box*4u+1u].xyz;
  uvec3 n=flowDims(box);
  vec3 q=(p-lo)/max(hi-lo,vec3(1e-6))*vec3(n)-.5;
  ivec3 base=ivec3(floor(q));
  vec3 f=q-vec3(base);
  FlowCells cells=FlowCells(frame.flowCells);
  uint first=floatBitsToUint(frame.flowBoxes[box*4u+2u].y);
  st=vec2(0);lit=vec3(0);
  float weight=0;
  for(int corner=0;corner<8;++corner) {
    ivec3 offset=ivec3(corner&1,(corner>>1)&1,corner>>2);
    ivec3 c=base+offset;
    if(any(lessThan(c,ivec3(0)))||any(greaterThanEqual(c,ivec3(n))))continue;
    vec3 w3=mix(1-f,f,vec3(offset));
    float w=w3.x*w3.y*w3.z;
    uvec2 cell=cells.data[first+(uint(c.z)*n.y+uint(c.y))*n.x+uint(c.x)];
    vec2 here=unpackHalf2x16(cell.x);
    st+=here*w;
    // The light is the smoke's (empty cells keep none): weighted by it.
    float ws=w*here.x;
    lit+=vec3(float(cell.y&1023u)/1023.,float((cell.y>>10)&1023u)/1023.,float(cell.y>>20)/4095.)*ws;
    weight+=ws;
  }
  lit=weight>0?lit/weight:vec3(1,1,0);
}
vec3 flowEmission(float temperature) {
  float x=clamp(temperature/max(uintBitsToFloat(frame.flowConfig.z),1e-3),0,1)*15;
  uint i=min(uint(x),14u);
  return mix(frame.flowEmission[i].rgb,frame.flowEmission[i+1u].rgb,x-float(i));
}
// The stretch [t0, t1] of a ray inside a box, within [0, far].
bool flowClip(uint box,vec3 origin,vec3 direction,float far,out float t0,out float t1) {
  vec3 lo=frame.flowBoxes[box*4u].xyz,hi=frame.flowBoxes[box*4u+1u].xyz;
  vec3 inv=1/(abs(direction)+1e-12)*sign(direction+1e-30);
  vec3 a=(lo-origin)*inv,b=(hi-origin)*inv;
  vec3 near3=min(a,b),far3=max(a,b);
  t0=max(max(near3.x,near3.y),max(near3.z,0));
  t1=min(min(far3.x,far3.y),min(far3.z,far));
  return t1>t0;
}
void flowMarch(vec3 origin,vec3 direction,float far,float jitter,inout vec3 light,inout float transmittance) {
  uint boxes=min(frame.flowConfig.x,8u);
  if(boxes==0u||frame.flowCells==0)return;
  float metersPerUnit=uintBitsToFloat(frame.flowConfig.w);
  float sigma=frame.flowMedium.x*metersPerUnit; // per world unit at density 1
  vec3 albedo=frame.flowMedium.yzw;
  vec3 toSun=normalize(-frame.lightDirection.xyz);
  // Henyey-Greenstein, forward scattering dust (g 0.3), per steradian.
  const float g=.3;
  float cosine=dot(direction,toSun);
  float phase=(1-g*g)/(12.566371*pow(max(1+g*g-2*g*cosine,1e-4),1.5));
  vec3 sun=frame.lightRadiance.rgb*phase;
  // The sky's light over the upper hemisphere, isotropic (per steradian).
  vec3 sky=max(frame.skyRadiance.rgb,frame.lightRadiance.rgb*.02)*.0795775;
  bool sunMap=rasterFogActive&&frame.volumeFrame.y!=0u&&frame.volumeGrid!=0;
  uint sunFirst=sunMap?rasterSunFirst():0u;
  // The boxes front to back (they never overlap).
  float entry[8];uint order[8];uint hit=0u;
  for(uint b=0u;b<boxes;++b) {
    float t0,t1;
    if(!flowClip(b,origin,direction,far,t0,t1))continue;
    uint k=hit++;
    while(k>0u&&entry[k-1u]>t0){entry[k]=entry[k-1u];order[k]=order[k-1u];--k;}
    entry[k]=t0;order[k]=b;
  }
  uint steps=max(frame.flowConfig.y,4u);
  for(uint h=0u;h<hit&&transmittance>1e-3;++h) {
    uint b=order[h];
    float t0,t1;
    flowClip(b,origin,direction,far,t0,t1);
    float dt=(t1-t0)/float(steps);
    vec4 fire=frame.flowBoxes[b*4u+3u]; // power (rgb), scale
    float sunVisible=-1; // the scene's shadow: the sun map's (every 8th smoke sample), else one ray at the first smoke
    uint taken=0u;
    for(uint i=0u;i<steps;++i) {
      vec3 p=origin+direction*(t0+(float(i)+jitter)*dt);
      vec2 st;vec3 lit;
      flowSample(b,p,st,lit);
      if(st.x<=1e-4&&st.y<=1e-4)continue;
      float segment=1-exp(-st.x*sigma*dt);
      vec3 emitted=flowEmission(st.y)*(dt*metersPerUnit);
      if(sunMap){if((taken++&7u)==0u)sunVisible=rasterSunLit(sunFirst,frame.volumeFrame.y,p,sunVisible<0?1:sunVisible);}
      else if(sunVisible<0)sunVisible=volumeShaftBlocked(p,toSun,1e4)?0:1;
      vec3 scattered=sun*(sunVisible*lit.x)+sky*lit.y+fire.rgb*(lit.z*fire.w);
      // The emission is the fire's own, unattenuated within its step.
      light+=transmittance*(emitted+albedo*segment*scattered*12.566371);
      transmittance*=1-segment;
      if(transmittance<1e-3)break;
    }
  }
}
