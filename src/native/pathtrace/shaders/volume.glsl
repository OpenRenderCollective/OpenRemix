// Volumetrics (volume.cpp; rtx.native.pathtrace.volumetrics). The light a
// participating medium scatters towards any direction is held in world
// space: nested cubic grids of cells around the camera, each level's cells
// twice the size of the one before, addressed by the cell's world coordinate
// modulo the grid size so a moving camera only replaces the cells that enter.
// A cell stores the scattered radiance per unit of scattering albedo
// (isotropic phase function: the incident light's mean over the sphere) and,
// in w, how many samples it holds (0: none yet). One more cell after the
// grids holds the light of the medium beyond them (volumeFar), and a second
// set of cells the environment's share of each, averaged over sixteen times
// as many samples.
//
// The update pass gives a share of the cells one sample each frame: the sun,
// two directions of the environment and the local lights (volumeLocal), each
// with one visibility ray, at a random point of the cell. Camera rays march the grids
// (volumeMarch) when the transparency passes compose the frame.
layout(buffer_reference,std430,buffer_reference_align=16) buffer VolumeCells { vec4 data[]; };
float volumeCell(uint level) { return frame.volumeParams.x*float(1u<<level); }
// The lowest cell coordinate of a level's window around the eye.
ivec3 volumeOrigin(vec3 eye,uint level) {
  return ivec3(floor(eye/volumeCell(level)))-int(frame.volumeConfig.y>>1);
}
ivec3 volumeWrap(ivec3 cell) {
  float n=float(frame.volumeConfig.y);
  return cell-ivec3(floor(vec3(cell)/n)*n);
}
uint volumeIndex(uint level,ivec3 cell) {
  uint n=frame.volumeConfig.y;uvec3 m=uvec3(volumeWrap(cell));
  return ((level*n+m.z)*n+m.y)*n+m.x;
}
// Extinction per world unit at a point.
float volumeDensity(vec3 p) {
  float density=frame.volumeMedium.w;
  if(frame.volumeHeight.w>0)
    density*=exp(-max(dot(frame.volumeHeight.xyz,p)-frame.volumeParams.w,0)*frame.volumeHeight.w);
  return density;
}
// A level's cells interpolated at a point (clamped to the level's window);
// w: the weight of the cells that hold samples.
vec4 volumeFetch(uint level,vec3 p,ivec3 origin,uint first) {
  int n=int(frame.volumeConfig.y);
  vec3 q=clamp(p/volumeCell(level)-.5,vec3(origin),vec3(origin+n-1));
  ivec3 base=min(ivec3(floor(q)),origin+n-2);
  vec3 f=q-vec3(base);
  VolumeCells cells=VolumeCells(frame.volumeGrid);
  vec4 sum=vec4(0);
  for(int corner=0;corner<8;++corner) {
    ivec3 offset=ivec3(corner&1,(corner>>1)&1,corner>>2);
    vec3 w3=mix(1-f,f,vec3(offset));
    vec4 cell=cells.data[first+volumeIndex(level,base+offset)];
    if(cell.w>0)sum+=vec4(cell.rgb,1)*(w3.x*w3.y*w3.z);
  }
  return sum;
}
vec4 volumeFetch(uint level,vec3 p,ivec3 origin) { return volumeFetch(level,p,origin,0u); }
// The cells are followed by the one for the medium beyond the grids, then by
// every cell's share of the environment (volumeUpdate) and the far cell's.
uint volumeSkyFirst() {
  uint n=frame.volumeConfig.y;
  return n*n*n*frame.volumeConfig.z+1u;
}
// Past the last level the medium holds the open sky's light: the sun and the
// environment's mean, unshadowed, in one cell after the grids. (The last
// level's border cells stretched outwards instead drew that level's window
// on the sky: a cube, its edges and a star at each corner.)
vec4 volumeFar() {
  uint n=frame.volumeConfig.y;
  return VolumeCells(frame.volumeGrid).data[n*n*n*frame.volumeConfig.z];
}
// The scattered radiance at a point: the finest level that holds it, faded
// into the next one over the window's outer two cells.
vec3 volumeLookup(vec3 p) {
  uint levels=frame.volumeConfig.z;int n=int(frame.volumeConfig.y);
  for(uint level=0;level<levels;++level) {
    ivec3 origin=volumeOrigin(frame.volumeEye.xyz,level);
    vec3 q=p/volumeCell(level)-.5;
    vec3 inside=min(q-vec3(origin),vec3(origin+n-1)-q);
    float border=min(inside.x,min(inside.y,inside.z));
    bool last=level+1==levels;
    if(border<0&&!last)continue;
    if(border<=0)break;
    vec4 value=volumeFetch(level,p,origin);
    vec3 result=value.w>0?value.rgb/value.w:vec3(0);
    float weight=clamp(border*.5,0,1)*(value.w>0?1.:0.);
    if(weight<1) {
      vec4 outer=last?volumeFar():volumeFetch(level+1,p,volumeOrigin(frame.volumeEye.xyz,level+1));
      if(last)outer.w=1;
      if(outer.w>0)result=mix(outer.rgb/outer.w,result,weight);
    }
    return result;
  }
  return volumeFar().rgb;
}
// What the medium between the camera and `far` along a ray adds to the
// radiance behind it and how much of that it lets through. Sample distances
// grow quadratically (the near medium counts most) and are jittered.
void volumeMarch(vec3 origin,vec3 direction,float far,out vec3 inscatter,out float transmittance) {
  inscatter=vec3(0);transmittance=1;
  if((frame.volumeConfig.x&1u)==0u||frame.volumeGrid==0)return;
  uint steps=max(frame.volumeFrame.z,1u);
  float reach=min(far,frame.volumeParams.y),jitter=random(),near=0;
  for(uint i=0;i<steps;++i) {
    float u=float(i+1)/float(steps),next=reach*u*u;
    vec3 p=origin+direction*mix(near,next,jitter);
    float segment=1-exp(-volumeDensity(p)*(next-near));
    if(segment>0)inscatter+=transmittance*segment*volumeLookup(p);
    transmittance*=1-segment;near=next;
  }
  inscatter*=frame.volumeMedium.rgb*frame.volumeParams.z;
}
// Raster fog's glow (volume.cpp, volume_policy.h RasterGlowHeader): with
// raster fog (volumeConfig x 0, y 1) the buffer holds a header of 128 light
// slots (four vec4 each), the sun's map and the sky's five (four vec4 each),
// the sky parts' radiance, and the counts (rasterGlowCounts); then
// volumeConfig.z lights' shadow cubes, the first `sharp` of volumeConfig.w
// texels a side and the rest of softSize; then the sun's map of volumeFrame.y
// texels a side (0: no sun), then the sky's of skySize (0: no sky). A cube
// texel holds the distance from the light to the first opaque surface that
// way (its reach if none); a map texel, the distance down from the map's
// plane above the camera.
layout(buffer_reference,std430,buffer_reference_align=4) buffer RasterShadows { float data[]; };
const uint rasterSunSlot=512u,rasterSkySlot=516u,rasterSkyRadianceSlot=536u,rasterCountsSlot=541u;
const uint rasterSkyMaps=5u,rasterGlowHeader=543u*4u;
vec4 rasterGlowSlot(uint slot,uint field) { return VolumeCells(frame.volumeGrid).data[slot*4u+field]; }
// sharp, softSize, softSteps, skySize.
uvec4 rasterGlowCounts() { return floatBitsToUint(VolumeCells(frame.volumeGrid).data[rasterCountsSlot]); }
// How far camera rays take samples of the sun and the sky.
float rasterGlowMarch() { return VolumeCells(frame.volumeGrid).data[rasterCountsSlot+1u].x; }
// The sky is left clear of the sun's and the sky's glow
// (TraceOptions::volumetricRasterClearSky).
bool rasterGlowClearSky() { return floatBitsToUint(VolumeCells(frame.volumeGrid).data[rasterCountsSlot+1u].y)!=0u; }
// The samples move every frame (TraceOptions::volumetricRasterTemporal).
bool rasterGlowTemporal() { return floatBitsToUint(VolumeCells(frame.volumeGrid).data[rasterCountsSlot+1u].z)!=0u; }
// The lights' samples a camera ray shares out (TraceOptions::volumetricRasterBudget; 0: none).
uint rasterGlowBudget() { return floatBitsToUint(VolumeCells(frame.volumeGrid).data[rasterCountsSlot+1u].w); }
// The first float of light `slot`'s cube, and its size; for slot
// volumeConfig.z, where the cubes end.
uint rasterCube(uint slot,out uint size) {
  uvec4 counts=rasterGlowCounts();
  uint sharp=counts.x,big=frame.volumeConfig.w;
  if(slot<sharp){size=big;return rasterGlowHeader+slot*6u*big*big;}
  size=counts.y;
  return rasterGlowHeader+sharp*6u*big*big+(slot-sharp)*6u*size*size;
}
uint rasterSunFirst() { uint size;return rasterCube(frame.volumeConfig.z,size); }
uint rasterSkyFirst(uint part) {
  uint skySize=rasterGlowCounts().w;
  return rasterSunFirst()+frame.volumeFrame.y*frame.volumeFrame.y+part*skySize*skySize;
}
// A cube face (0..5: +x -x +y -y +z -z) and a point of it in [-1, 1]^2 as a
// direction, and back.
vec3 rasterCubeDirection(uint face,vec2 uv) {
  uint axis=face>>1;vec3 d;
  d[axis]=(face&1u)!=0u?-1.:1.;d[(axis+1u)%3u]=uv.x;d[(axis+2u)%3u]=uv.y;
  return d;
}
uint rasterCubeFace(vec3 d,out vec2 uv) {
  vec3 a=abs(d);
  uint axis=a.x>=a.y&&a.x>=a.z?0u:a.y>=a.z?1u:2u;
  uv=vec2(d[(axis+1u)%3u],d[(axis+2u)%3u])/max(a[axis],1e-20);
  return axis*2u+(d[axis]<0?1u:0u);
}
// The four texels of a map nearest a point (in texels), each passing if
// `distance` is short of its surface by `bias`: a texel's width of penumbra,
// so edges do not crawl.
float rasterCompare(uint first,uint size,vec2 q,float distance,float bias) {
  RasterShadows maps=RasterShadows(frame.volumeGrid);
  ivec2 base=ivec2(floor(q));vec2 f=q-vec2(base);
  float lit=0;
  for(int corner=0;corner<4;++corner) {
    ivec2 texel=clamp(base+ivec2(corner&1,corner>>1),ivec2(0),ivec2(size-1));
    float w=(corner&1)!=0?f.x:1-f.x;w*=(corner>>1)!=0?f.y:1-f.y;
    if(distance<maps.data[first+uint(texel.y)*size+uint(texel.x)]-bias)lit+=w;
  }
  return lit;
}
// How much of light `slot`'s light reaches a point `offset` from its cube's
// centre.
float rasterShadow(uint slot,vec3 offset) {
  uint size;uint first=rasterCube(slot,size);
  vec2 uv;uint face=rasterCubeFace(offset,uv);
  float distance=length(offset);
  return rasterCompare(first+face*size*size,size,(uv*.5+.5)*float(size)-.5,distance,distance*3/float(size));
}
// How much light reaches a point by the map at header vec4 `block` (the
// sun's or a sky part's, volume_policy.h RasterGlowMap) whose texels start at
// `first`; -1 off the map.
float rasterMapShadow(uint block,uint first,uint size,vec3 p) {
  vec4 centre=rasterGlowSlot(block/4u,0u),right=rasterGlowSlot(block/4u,1u);
  vec4 up=rasterGlowSlot(block/4u,2u),toward=rasterGlowSlot(block/4u,3u);
  vec3 q=p-centre.xyz;
  vec2 xy=vec2(dot(q,right.xyz),dot(q,up.xyz))/centre.w;
  if(any(greaterThan(abs(xy),vec2(1))))return -1;
  float texel=2*centre.w/float(size);
  return rasterCompare(first,size,(xy*.5+.5)*float(size)-.5,right.w-dot(q,toward.xyz),1.5*texel);
}
#ifdef VOLUME_UPDATE_PASS
// The nearest opaque surface from `origin` along `direction` within
// [minimum, maximum]: as a shadow ray sees it, but blended sheets let the
// light through (the glow behind a window is not cut off at the glass).
// A light's cube rays start inside the place they light and meet its walls'
// fronts, as a shadow ray towards the light meets them from the lit point.
// The sun's and the sky's map rays (`fromOutside`) start far outside the
// world and travel with the light: a one-sided surface stops them where they
// meet its back, the side a shadow ray from below would meet. Else a sealed
// world's ceilings (one sided, nothing above them) let them through to the
// floor beneath, and closed rooms and tunnels glowed with sunlight.
// (With solidBackFaces both sides stop every ray.)
float rasterShadowLayer(accelerationStructureEXT scene,vec3 origin,vec3 direction,float minimum,float maximum,
                        bool fromOutside) {
  rayQueryEXT query;
  uint flags=shadowFlags();
  // Hardware face culling (traceFlags) culls the faces this ray passes.
  if(fromOutside&&(flags&gl_RayFlagsCullBackFacingTrianglesEXT)!=0u)
    flags=(flags&~gl_RayFlagsCullBackFacingTrianglesEXT)|gl_RayFlagsCullFrontFacingTrianglesEXT;
  rayQueryInitializeEXT(query,scene,flags,shadowMask(),origin,minimum,direction,maximum);
  while(rayQueryProceedEXT(query)) {
    if(rayQueryGetIntersectionTypeEXT(query,false)!=gl_RayQueryCandidateIntersectionTriangleEXT)continue;
    Surface s=surfaces[rayQueryGetIntersectionInstanceCustomIndexEXT(query,false)+rayQueryGetIntersectionGeometryIndexEXT(query,false)];
    s.indices=s.traceIndices;
    if(enableDecals&&decalSurface(s))continue;
    if((s.state.w&4)==0&&passesBacks(rayShadow)&&rayQueryGetIntersectionFrontFaceEXT(query,false)==fromOutside)continue;
    if((s.state.w&2)!=0)continue;
    if(!acceptCandidate(s,rayQueryGetIntersectionPrimitiveIndexEXT(query,false),rayQueryGetIntersectionBarycentricsEXT(query,false),origin,direction,false))continue;
    rayQueryConfirmIntersectionEXT(query);
  }
  return rayQueryGetIntersectionTypeEXT(query,true)!=gl_RayQueryCommittedIntersectionNoneEXT?rayQueryGetIntersectionTEXT(query,true):maximum;
}
float rasterShadowRay(vec3 origin,vec3 direction,float minimum,float maximum,bool fromOutside) {
  float distance=maximum;
  if(maximum<=minimum)return maximum;
  if((frame.target.z&1)!=0)distance=rasterShadowLayer(staticScene,origin,direction,minimum,distance,fromOutside);
  if((frame.target.z&2)!=0)distance=rasterShadowLayer(dynamicScene,origin,direction,minimum,distance,fromOutside);
  return distance;
}
// One texel of a map (rasterMapShadow): a ray against the map's direction
// from its plane, `height` above the camera.
void rasterMapTexel(uint block,uint first,uint size,uint index) {
  vec4 centre=rasterGlowSlot(block/4u,0u),right=rasterGlowSlot(block/4u,1u);
  vec4 up=rasterGlowSlot(block/4u,2u),toward=rasterGlowSlot(block/4u,3u);
  vec2 xy=((vec2(index%size,index/size)+.5)/float(size)*2-1)*centre.w;
  vec3 origin=centre.xyz+right.xyz*xy.x+up.xyz*xy.y+toward.xyz*right.w;
  RasterShadows(frame.volumeGrid).data[first+index]=rasterShadowRay(origin,-toward.xyz,0,2*right.w,true);
}
// A sky part's mean radiance (volume_policy.h RasterGlowHeader): part 0 the
// cap within cosine 0.8 of the zenith, parts 1..4 the quarters of the band
// below it, about +a, +b, -a, -b (the axes after the up axis). An 8x8 grid
// over the part, the same every frame: nothing to settle.
void rasterSkyRadiance(uint part) {
  uint upAxis=uint(frame.upAxis),a=(upAxis+1u)%3u,b=(upAxis+2u)%3u;
  vec3 sum=vec3(0);
  for(uint i=0u;i<64u;++i) {
    vec2 u=(vec2(i&7u,i>>3)+.5)/8;
    float z=part==0u?mix(.8,1.,u.x):.8*u.x;
    float angle=part==0u?6.28318530718*u.y:1.57079632679*(float(part-1u)+u.y-.5);
    float r=sqrt(max(0,1-z*z));
    vec3 direction=vec3(0);direction[upAxis]=z;direction[a]=r*cos(angle);direction[b]=r*sin(angle);
    sum+=environmentRadiance(direction);
  }
  sum*=frame.volumeLightScales.w/64;
  if(any(isnan(sum))||any(isinf(sum)))sum=vec3(0);
  VolumeCells(frame.volumeGrid).data[rasterSkyRadianceSlot+part]=vec4(sum,0);
}
// One thread of raster fog's glow (volume_policy.h rasterGlowFrame): a texel
// of a glowing light's shadow cube, from where the slot says its rays start
// (a sphere light's surface: a lamp's own bulb does not hide it); past the
// cubes, the sun's map, the sky's, and a sky part's radiance.
void rasterShadowTexel(uint index) {
  if(frame.volumeGrid==0)return;
  uvec4 counts=rasterGlowCounts();
  uint lights=frame.volumeConfig.z,sharp=counts.x,big=frame.volumeConfig.w,small=counts.y;
  uint sharpTexels=sharp*6u*big*big,cubeTexels=sharpTexels+(lights-sharp)*6u*small*small;
  if(index<cubeTexels) {
    uint size=index<sharpTexels?big:small,perLight=6u*size*size;
    uint rest=index<sharpTexels?index:index-sharpTexels;
    uint slot=(index<sharpTexels?0u:sharp)+rest/perLight,local=rest%perLight;
    uint face=local/(size*size),texel=local%(size*size);
    vec2 uv=(vec2(texel%size,texel/size)+.5)/float(size)*2-1;
    vec4 originReach=rasterGlowSlot(slot,0u),limits=rasterGlowSlot(slot,3u);
    uint first=rasterCube(slot,size);
    RasterShadows(frame.volumeGrid).data[first+local]=
        rasterShadowRay(originReach.xyz,normalize(rasterCubeDirection(face,uv)),limits.y,originReach.w,false);
    return;
  }
  index-=cubeTexels;
  uint sunSize=frame.volumeFrame.y;
  if(index<sunSize*sunSize){rasterMapTexel(rasterSunSlot,rasterSunFirst(),sunSize,index);return;}
  index-=sunSize*sunSize;
  uint skySize=counts.w,skyTexels=skySize*skySize;
  if(index<rasterSkyMaps*skyTexels) {
    uint part=index/skyTexels;
    rasterMapTexel(rasterSkySlot+part*4u,rasterSkyFirst(part),skySize,index%skyTexels);
    return;
  }
  index-=rasterSkyMaps*skyTexels;
  if(skySize!=0u&&index<rasterSkyMaps)rasterSkyRadiance(index);
}
// A local emitter's volumetric radiance scale times its source's share
// (lights, emissive surfaces: Frame::volumeLightScales). Emissive surfaces
// store theirs negated less one (light_bvh.cpp).
float volumeEmitterScale(LightEmitter light) {
  float v=light.corners[1].w;
  return v<0?(-1-v)*frame.volumeLightScales.z:v*frame.volumeLightScales.y;
}
// What a local light sends to a point of the medium, unshadowed: its radiance
// times its solid angle from there over 4 pi (isotropic phase). Distances
// under half a cell are held there: a cell stands for its volume, and the
// light's volumetric radiance scale (volumeEmitterScale) applies. `endpoint`: the
// point of the emitter to test visibility to.
vec3 volumeCandidate(LightEmitter light,vec3 p,float size,inout uint state,out vec3 endpoint) {
  endpoint=p;
  vec3 toCentre=light.positionRadius.xyz-p;
  float falloff=emitterFalloff(light,dot(toCentre,toCentre))*clearanceFade(light,dot(toCentre,toCentre));
  if(falloff==0)return vec3(0);
  float floor2=.25*size*size,fraction;
  if(light.radiance.w!=0) {
    vec3 a=light.corners[0].xyz,b=light.corners[1].xyz,c=light.corners[2].xyz;
    vec3 normal=cross(b-a,c-a);float twiceArea=length(normal);
    if(twiceArea<=1e-12)return vec3(0);
    normal/=twiceArea;
    float u=lightRandom(state),v=lightRandom(state);
    endpoint=a+sqrt(u)*((1-v)*(b-a)+v*(c-a));
    vec3 delta=endpoint-p;float distance2=dot(delta,delta);
    if(distance2<=1e-12)return vec3(0);
    float cosine=dot(normal,-delta*inversesqrt(distance2));
    if(light.radiance.w>1)cosine=abs(cosine);
    if(cosine<=0)return vec3(0);
    fraction=.5*twiceArea*cosine/(4*3.14159265359*max(distance2,floor2));
    endpoint=offsetRay(endpoint,dot(normal,-delta)>0?normal:-normal);
  } else {
    float radius=light.positionRadius.w,distance2=max(dot(toCentre,toCentre),floor2);
    float sinMax2=min(1,radius*radius/distance2);
    fraction=.5*sinMax2/(1+sqrt(max(0,1-sinMax2)));
    // A point of the sphere, for a penumbra as wide as the emitter.
    vec3 offset=vec3(lightRandom(state),lightRandom(state),lightRandom(state))*2-1;
    endpoint=clearedEndpoint(light,p,light.positionRadius.xyz+offset*(radius*.577));
  }
  vec3 delta=endpoint-p;
  if(dot(delta,delta)<=1e-12)return vec3(0);
  return emitterRadiance(light,-normalize(delta))*(falloff*fraction*frame.localScale.x*volumeEmitterScale(light));
}
// The local lights at a point of the medium, with two visibility rays. Up to
// 64 lights: every one is evaluated. More: 32 candidates drawn from a cell
// pool's slots (regir.glsl), or from the tree by the same normal-free
// weights. Of what they would send unshadowed, the largest term is traced by
// itself and one of the others stands for the rest, chosen by its share.
// (One light drawn by the tree's weights alone, which know neither a spot's
// cone nor which side an emitter faces, left rare bright samples of a far
// light in the cells around a near one: pale fireflies beside a red lamp.)
vec3 volumeLocal(vec3 p,float size,inout uint state) {
  if(!enableLocalLights||frame.localConfig.x==0||frame.lightNodes==0)return vec3(0);
  LightNodes nodes=LightNodes(frame.lightNodes);
  LightEmitters emitters=LightEmitters(frame.lightEmitters);
  uint lights=nodes.data[0].links.w;
  bool every=lights<=64u;
  uint count=every?2u*lights-1u:32u;
  uint pool=every?regirNone:regirPool(p,state);
  vec3 best=vec3(0),bestEndpoint=p,chosen=vec3(0),chosenEndpoint=p,endpoint;
  float bestWeight=0,chosenWeight=0,rest=0;
  bool bestCarried=false,chosenCarried=false;
  for(uint i=0;i<count;++i) {
    uint leaf=i;float pmf=1;
    if(every) {
      if(nodes.data[i].links.w!=1u)continue;
    } else {
      float u=(float(i)+lightRandom(state))/float(count);
      if(pool==regirNone||!regirSample(pool,u,leaf,pmf)) {
        leaf=0;pmf=1;
        while(nodes.data[leaf].links.w>1) {
          uvec4 links=nodes.data[leaf].links;
          float a=regirWeight(nodes.data[links.x],p,p),b=regirWeight(nodes.data[links.y],p,p);
          if(a==0&&b==0){pmf=0;break;}
          float split=lightSplit(a,b);
          if(u<split){leaf=links.x;pmf*=split;u/=split;}else{leaf=links.y;pmf*=1-split;u=(u-split)/(1-split);}
          u=min(u,.99999994);
        }
      }
      if(pmf<=0)continue;
      pmf*=float(count);
    }
    float share;uint emitter=leafEmitter(emitters,nodes.data[leaf].links,state,share);
    vec3 radiance=volumeCandidate(emitters.data[emitter],p,size,state,endpoint)/(pmf*share);
    float weight=dot(radiance,vec3(.2126,.7152,.0722));
    if(weight<=0)continue;
    bool carried=carriedLight(emitters.data[emitter]);
    // The largest so far is held apart; the one it replaces joins the rest.
    if(weight>bestWeight) {
      vec3 r=best,e=bestEndpoint;float w=bestWeight;bool c=bestCarried;
      best=radiance;bestEndpoint=endpoint;bestWeight=weight;bestCarried=carried;
      radiance=r;endpoint=e;weight=w;carried=c;
      if(weight<=0)continue;
    }
    rest+=weight;
    if(lightRandom(state)*rest<weight){chosen=radiance;chosenEndpoint=endpoint;chosenWeight=weight;chosenCarried=carried;}
  }
  vec3 sum=vec3(0);
  if(bestWeight>0)sum+=best*localVisibility(p,bestEndpoint,bestCarried);
  if(chosenWeight>0)sum+=chosen*(rest/chosenWeight)*localVisibility(p,chosenEndpoint,chosenCarried);
  return sum;
}
void volumeUpdate(uint index) {
  if(frame.volumeConfig.x==0u&&frame.volumeConfig.y==1u){rasterShadowTexel(index);return;}
  uint n=frame.volumeConfig.y,levels=frame.volumeConfig.z,perLevel=n*n*n,total=perLevel*levels;
  if(frame.volumeGrid==0||index>total)return;
  VolumeCells cells=VolumeCells(frame.volumeGrid);
  uint skyFirst=volumeSkyFirst();
  if(index==total) {
    // The cell past the grids (volumeFar): sixteen directions of the
    // environment a frame, and the sun.
    uint state=hash(frame.volumeFrame.x^0x66617221u);
    vec3 sky=vec3(0);
    for(uint i=0;i<16u;++i) {
      float z=1-2*lightRandom(state),angle=6.28318530718*lightRandom(state),r=sqrt(max(0,1-z*z));
      sky+=environmentRadiance(vec3(r*cos(angle),r*sin(angle),z))*(frame.volumeLightScales.w/16.0);
    }
    if(any(isnan(sky))||any(isinf(sky)))sky=vec3(0);
    vec4 stored=cells.data[skyFirst+total];
    if(frame.volumeFrame.w!=0u)stored=vec4(0);
    float count=min(stored.w+1,32);
    stored=vec4(mix(stored.rgb,sky,1/count),count);
    cells.data[skyFirst+total]=stored;
    cells.data[total]=vec4(stored.rgb+.25*frame.lightRadiance.rgb*frame.lightRadiance.w*frame.volumeLightScales.x,count);
    return;
  }
  uint level=index/perLevel,local=index%perLevel;
  ivec3 slot=ivec3(local%n,(local/n)%n,local/(n*n));
  // The cell of this level's window stored in the slot.
  ivec3 origin=volumeOrigin(frame.volumeEye.xyz,level);
  ivec3 cell=origin+volumeWrap(slot-origin);
  float size=volumeCell(level);
  // What the cell holds, and the environment's share of it. The two are
  // averaged apart: the sun and the lamps change and a few samples of them
  // are little noise, while the sky seen through an opening is most often
  // missed and needs many samples (a short average of it made the cells of a
  // covered place flicker like static) but hardly changes.
  vec4 stored=cells.data[index],storedSky=cells.data[skyFirst+index];
  // A cell that was outside last frame's window holds another place's light:
  // it starts from the next level's value there, or empty.
  ivec3 previous=volumeOrigin(frame.volumePrevious.xyz,level);
  bool entered=frame.volumeFrame.w==1u||any(lessThan(cell,previous))||any(greaterThanEqual(cell,previous+int(n)));
  // Cells lit for sprites and smoke (volumeConfig.x bit 1) never start from the
  // open sky's light beyond the grids: indoors that made squares of smoke glow
  // in the dark. Those for the smoke alone (bit 3) stay empty until it comes.
  bool overlays=(frame.volumeConfig.x&2u)!=0u,forSmoke=(frame.volumeConfig.x&8u)!=0u;
  if(entered) {
    stored=storedSky=vec4(0);
    if(frame.volumeFrame.w!=1u&&!forSmoke&&!(overlays&&level+1==levels)) {
      vec3 centre=(vec3(cell)+.5)*size;
      ivec3 outerOrigin=volumeOrigin(frame.volumeEye.xyz,level+1);
      vec4 outer=level+1<levels?volumeFetch(level+1,centre,outerOrigin):vec4(volumeFar().rgb,volumeFar().w>0?1.:0.);
      vec4 outerSky=level+1<levels?volumeFetch(level+1,centre,outerOrigin,skyFirst)
                                  :vec4(cells.data[skyFirst+total].rgb,cells.data[skyFirst+total].w>0?1.:0.);
      if(outer.w>0)stored=vec4(outer.rgb/outer.w,1);
      if(outerSky.w>0)storedSky=vec4(outerSky.rgb/outerSky.w,1);
    }
  }
  bool due=(hash(index)+frame.volumeFrame.x)%max(frame.volumeConfig.w,1u)==0u;
  // The sun or the sky is another: what the cells hold counts for one sample.
  if(frame.volumeFrame.w==2u){stored.w=min(stored.w,1);storedSky.w=min(storedSky.w,1);}
  // Whether the smoke is about here: in the cell, or in one beside it, which
  // its samples interpolate.
  bool within=false;
  if(overlays&&(due||stored.w<=1)) {
    vec3 low=(vec3(cell)-1)*size,high=(vec3(cell)+2)*size;
    for(uint b=0u;b<min(frame.flowConfig.x,8u)&&!within;++b)
      within=all(lessThan(low,frame.flowBoxes[b*5u+1u].xyz))&&all(greaterThan(high,frame.flowBoxes[b*5u].xyz));
  }
  // (New smoke does not wait its turn.)
  due=due||(within&&stored.w<=1);
  if(!due) {
    if(entered||frame.volumeFrame.w==2u){cells.data[index]=stored;cells.data[skyFirst+index]=storedSky;}
    return;
  }
  if(forSmoke&&!within) {
    // (Nor do they keep their light once it has gone: the next smoke here, and
    // what its walls reflect, had that of another hour.)
    cells.data[index]=cells.data[skyFirst+index]=vec4(0);
    return;
  }
  uint state=hash(index^hash(frame.volumeFrame.x^0x766f6c75u));
  // (A new one of the smoke's shows at once: it starts with several samples.)
  uint takes=within&&stored.w<=1?8u:1u;
  vec3 p=vec3(0),light=vec3(0),sky=vec3(0);
  uint taken=0u;
  for(uint take=0u;take<takes;++take) {
  // Smoke's light is taken where it is, and a sprite's on the side of its
  // cell's middle: a cell that a wall runs through would else bring in the
  // light behind that wall, and its neighbours take it on.
  bool there=false;
  for(uint i=0u;i<(within?6u:0u)&&!there;++i) {
    p=(vec3(cell)+vec3(lightRandom(state),lightRandom(state),lightRandom(state)))*size;
    there=flowAt(p);
  }
  if(!there&&!forSmoke) {
    p=(vec3(cell)+vec3(lightRandom(state),lightRandom(state),lightRandom(state)))*size;
    vec3 middle=(vec3(cell)+.5)*size;
    // (From the middle: the world's walls stop a ray from inside only. A cell
    // whose middle is outside may take light from in here, which harms nothing.)
    there=!overlays||dot(localVisibility(middle,p),vec3(1))>1.5;
  }
  if(!there)continue;
  ++taken;
  // The sun: lightRadiance is its irradiance over pi (see direct()).
  if(any(greaterThan(frame.lightRadiance.rgb,vec3(0)))) {
    vec3 centre=-frame.lightDirection.xyz,direction=centre;
    if(frame.sun.x>0) {
      float angle=6.28318530718*lightRandom(state),u=lightRandom(state);
      vec3 t=normalize(cross(abs(centre.z)<.999?vec3(0,0,1):vec3(0,1,0),centre));
      direction=normalize(centre+frame.sun.x*sqrt(u)*(cos(angle)*t+sin(angle)*cross(centre,t)));
    }
    light+=.25*frame.lightRadiance.rgb*frame.lightRadiance.w*frame.volumeLightScales.x*cloudShadow(p)*shadow(p,direction);
  }
  // The environment: two uniform directions (their density cancels the phase).
  for(uint i=0;i<2u;++i) {
    float z=1-2*lightRandom(state),angle=6.28318530718*lightRandom(state),r=sqrt(max(0,1-z*z));
    vec3 direction=vec3(r*cos(angle),r*sin(angle),z);
    vec3 radiance=environmentRadiance(direction)*frame.volumeLightScales.w;
    if(any(greaterThan(radiance,vec3(0))))sky+=.5*radiance*shadow(p,direction);
  }
  light+=volumeLocal(p,size,state);
  // The light the surfaces around reflect (volumeConfig.x bit 2): one uniform
  // direction (its density cancels the phase, as the environment's). What
  // the surface it meets sends back is its colour times the mean radiance
  // incident there, read from the cells half a cell off it: the cells' own
  // light, so every bounce is in it after some frames, for the one ray. (A
  // diffuse surface under light from every side sends its colour times that
  // mean; its emission is the local lights' above, the sky's a ray's that
  // meets nothing.)
  if((frame.volumeConfig.x&4u)!=0u) {
    float z=1-2*lightRandom(state),angle=6.28318530718*lightRandom(state),r=sqrt(max(0,1-z*z));
    vec3 direction=vec3(r*cos(angle),r*sin(angle),z);
    // (A cell's footprint: the surface's colour from a coarse mip.)
    coneWidth=.5*size;coneSpread=.5;
    Hit hit=secondaryHit(p,direction);
    coneSpread=-1;
    if(hit.t<1e30&&!hit.blended) {
      vec3 normal=dot(hit.ng,direction)>0?-hit.ng:hit.ng;
      vec4 held=vec4(0);
      if(overlays) {
        // What the cells there hold, of this size or the next.
        vec3 before=hit.p+normal*(.5*size);
        for(uint l=level;l<min(level+2u,levels)&&held.w<=0;++l)held=volumeFetch(l,before,volumeOrigin(frame.volumeEye.xyz,l));
      }
      if(held.w>0)
        light+=clamp(hit.color.rgb,0,1)*held.rgb/held.w;
      else if(overlays) {
        // (A sprite's cells: dark till those are lit, in some frames.)
        if(within) {
        // These cells may hold nothing at the wall, and past them the open
        // sky's light, which every wall of a dark room then gave back. The sun
        // and the lamps at the wall itself, by a ray each, and the sky as here.
        vec3 at=hit.p+normal*(.02*size),toSun=-frame.lightDirection.xyz;
        float cosine=dot(normal,toSun);
        vec3 onWall=storedSky.rgb+2*volumeLocal(at,size,state);
        if(cosine>0&&any(greaterThan(frame.lightRadiance.rgb,vec3(0))))
          onWall+=frame.lightRadiance.rgb*frame.lightRadiance.w*frame.volumeLightScales.x*cosine*cloudShadow(at)*shadow(at,toSun);
        light+=clamp(hit.color.rgb,0,1)*onWall;
        }
      } else
        light+=clamp(hit.color.rgb,0,1)*volumeLookup(hit.p+normal*(.5*size));
    }
  }
  }
  if(taken==0u) {
    if(entered){cells.data[index]=stored;cells.data[skyFirst+index]=storedSky;}
    return;
  }
  light/=float(taken);sky/=float(taken);
  if(any(isnan(light))||any(isinf(light)))light=vec3(0);
  if(any(isnan(sky))||any(isinf(sky)))sky=vec3(0);
  float history=float(max(frame.volumeFrame.y,1u));
  float count=min(stored.w+float(taken),history),skyCount=min(storedSky.w+float(taken),history*16);
  vec3 direct=mix(max(stored.rgb-storedSky.rgb,vec3(0)),light,min(float(taken)/count,1));
  storedSky=vec4(mix(storedSky.rgb,sky,min(float(taken)/skyCount,1)),skyCount);
  // Even so a cell the sky seldom reaches glowed for seconds after a sample
  // that found it, alone among dark ones. Neighbouring cells see nearly the
  // same sky: each update the cell's share is averaged with that of one
  // neighbour its sample point sees (so not through a wall), which spreads
  // every sample over about three cells in each direction.
  {
    uint side=hash(state^0x6e656967u)%6u;
    ivec3 step=ivec3(0);step[side>>1]=(side&1u)!=0u?1:-1;
    ivec3 neighbour=cell+step;
    if(all(greaterThanEqual(neighbour,origin))&&all(lessThan(neighbour,origin+int(n)))) {
      uint beside=volumeIndex(level,neighbour);
      vec4 other=cells.data[skyFirst+beside];
      if(other.w>0&&dot(localVisibility(p,(vec3(neighbour)+.5)*size),vec3(1))>1.5) {
        storedSky.rgb=mix(storedSky.rgb,other.rgb,.5);
        // Smoke shows its cells' differences as squares: it shares the rest too.
        if(within)direct=mix(direct,max(cells.data[beside].rgb-other.rgb,vec3(0)),.35);
      }
    }
  }
  cells.data[skyFirst+index]=storedSky;
  cells.data[index]=vec4(direct+storedSky.rgb,count);
}
#endif
