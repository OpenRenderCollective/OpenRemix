// Physics effects (scene::FlowRender, remix_physics_ext.h): NVIDIA Flow's fire
// and smoke, marched by camera rays in the camera fog pass (cameraFogScatter).
// The simulation's grid arrives as at most eight boxes of 8^3 bricks
// (frame.flowBoxes, five vec4 a box; scene::FlowVolumeBox): a map from a
// box's bricks to those that hold something, which the march steps over the
// rest by, and four bytes a cell. A sample reads two cells, a random one near
// it and its mirror image, so that the mean over samples is a quadratic
// B-spline's: smooth where the grid's cells would show, for a quarter of
// trilinear's reads.
// Smoke absorbs and scatters: extinction frame.flowMedia[box].x per metre at
// density 1, albedo the bits of .y (.x below 0: a box whose smoke tells
// how dark it is where others have their heat). The fire emits by its temperature
// (frame.flowEmission, radiance per metre of path), and in a large one its
// glowing soot hides what burns behind (.z per metre, in the hottest gas). The sun's and the sky's
// transmittance through the smoke are in its cells (Flow's brick export); the
// fire's light on it is that of its glow. The scene's shadow on the sun:
// raster fog's sun map where it runs, else one ray a box. The sky's and the
// lamps' light at the smoke, shadowed by the scene, comes from the
// volumetrics' cells (flowSceneLight), lit while there is smoke to see.
// The cell at c of a box: (smoke, temperature) and (sun, sky) transmittance
// (stored as its root).
// near3, word: a brick of the box and its word in the map, read already.
bool flowCell(FlowCells cells,uint first,uvec3 n,float contrast,ivec3 near3,uint word,ivec3 c,out vec2 st,out vec2 lit) {
  st=vec2(0);lit=vec2(1);
  uint brick=word;
  if((c>>3)!=near3) {
    if(any(lessThan(c,ivec3(0)))||any(greaterThanEqual(c,ivec3(n*8u))))return false;
    brick=flowBrick(first,n,c>>3);
  }
  if(brick<2u)return false;
  brick=flowBrickBase(brick);
  uvec3 l=uvec3(c&7);
  uint cell=cells.data[brick+4u+((l.z<<6)|(l.y<<3)|l.x)];
  if((cell&0x3ffffu)==0u)return false;
  float root=float(cell&1023u)/1023.,heat=float((cell>>10)&255u)/255.;
  st=vec2(root*root*uintBitsToFloat(cells.data[brick+2u]),
          heat>0?pow(heat,contrast)*uintBitsToFloat(cells.data[brick+3u]):0.);
  lit=vec2((cell>>18)&127u,cell>>25)/127.;lit*=lit;
  return true;
}
vec3 flowEmission(float temperature) {
  float x=clamp(temperature/max(uintBitsToFloat(frame.flowConfig.z),1e-3),0,1)*15;
  uint i=min(uint(x),14u);
  return mix(frame.flowEmission[i].rgb,frame.flowEmission[i+1u].rgb,x-float(i));
}
// A level of the cells that light the smoke (frame.flowLight, volume.glsl's
// layout) at p: the whole light and the sky's share of it, each a mean over
// the sphere; w: the weight of the cells that hold samples. False outside
// the level's window.
bool flowLightFetch(vec3 p,uint level,uint n,uint levels,float cellSize,out vec4 all_,out vec4 sky) {
  all_=sky=vec4(0);
  ivec3 low=ivec3(floor(frame.eye.xyz/cellSize))-int(n>>1);
  vec3 q=p/cellSize-.5;
  ivec3 base=ivec3(floor(q));
  if(any(lessThan(base,low))||any(greaterThanEqual(base+1,low+int(n))))return false;
  vec3 f=q-vec3(base);
  VolumeCells cells=VolumeCells(frame.flowLight);
  uint skyFirst=n*n*n*levels+1u;
  for(int corner=0;corner<8;++corner) {
    ivec3 offset=ivec3(corner&1,(corner>>1)&1,corner>>2);
    ivec3 c=base+offset;
    uvec3 m=uvec3(c-ivec3(floor(vec3(c)/float(n)))*int(n));
    uint index=((level*n+m.z)*n+m.y)*n+m.x;
    vec4 cell=cells.data[index];
    if(cell.w<=0)continue;
    vec3 w3=mix(1-f,f,vec3(offset));
    float w=w3.x*w3.y*w3.z;
    all_+=vec4(cell.rgb,1)*w;
    sky+=vec4(cells.data[skyFirst+index].rgb,1)*w;
  }
  return true;
}
// The scene's light on smoke at p but the sun's: the sky's and the lamps'
// (with what surfaces reflect), means over the sphere. The finest level with
// samples there. False where none has any (the cells' first frames, or past
// them), never the open sky's light as volumeLookup's: indoors that flashes.
bool flowSceneLight(vec3 p,float sunVisible,out vec3 sky,out vec3 lamps) {
  sky=lamps=vec3(0);
  if(frame.flowLight==0)return false;
  float cellSize=frame.flowBoxes[2].z;
  uint grid=floatBitsToUint(frame.flowBoxes[2].w),n=grid&0xffffu,levels=grid>>16;
  for(uint level=0u;level<levels;++level,cellSize*=2) {
    vec4 all_,open;
    if(!flowLightFetch(p,level,n,levels,cellSize,all_,open)||all_.w<=0)continue;
    sky=open.rgb/open.w;
    // The cells hold the sun too, which the march lights by itself.
    vec3 sun=.25*frame.lightRadiance.rgb*frame.lightRadiance.w*frame.volumeLightScales.x;
    lamps=max(all_.rgb/all_.w-sky-sun*sunVisible,vec3(0));
    return true;
  }
  return false;
}
// What the last march took from what lies behind the smoke, for overlays drawn
// after the traced frame: the sums of each step's share, by 1, its distance
// and its distance squared.
vec3 flowTaken=vec3(0);
void flowMarch(vec3 origin,vec3 direction,float far,ivec2 noise,float jitter,inout vec3 light,inout float transmittance) {
  uint boxes=min(frame.flowConfig.x,8u);
  flowTaken=vec3(0);
  if(boxes==0u||frame.flowCells==0)return;
  float metersPerUnit=uintBitsToFloat(frame.flowConfig.w);
  vec3 toSun=normalize(-frame.lightDirection.xyz);
  // Henyey-Greenstein, forward scattering dust (g 0.3), per steradian.
  const float g=.3;
  float cosine=dot(direction,toSun);
  float phase=(1-g*g)/(12.566371*pow(max(1+g*g-2*g*cosine,1e-4),1.5));
  // (lightRadiance is the sun's irradiance over pi; the march below takes
  // light as 4 pi times the mean over the sphere.)
  vec3 sun=frame.lightRadiance.rgb*(phase*.25);
  // The sky's light without the cells: as far as straight up is open.
  vec3 openSky=max(frame.skyRadiance.rgb,frame.lightRadiance.rgb*.02);
  vec3 up=vec3(0);up[uint(frame.upAxis)]=1;
  bool sunMap=rasterFogActive&&frame.volumeFrame.y!=0u&&frame.volumeGrid!=0;
  uint sunFirst=sunMap?rasterSunFirst():0u;
  // The boxes front to back.
  float entry[8];uint order[8];uint hit=0u;
  for(uint b=0u;b<boxes;++b) {
    float t0,t1;
    if(!flowClip(b,origin,direction,far,t0,t1))continue;
    uint k=hit++;
    while(k>0u&&entry[k-1u]>t0){entry[k]=entry[k-1u];order[k]=order[k-1u];--k;}
    entry[k]=t0;order[k]=b;
  }
  if(hit==0u)return;
  // Where each sample's cell is taken: a low discrepancy sequence along the
  // ray, from another start each pixel and frame.
  vec3 offsets=vec3(cameraFogJitter(noise+ivec2(11,47),true),cameraFogJitter(noise+ivec2(71,23),true),
                    cameraFogJitter(noise+ivec2(43,89),true));
  uint most=max(frame.flowConfig.y,4u);
  // The boxes with fire: each lights the smoke of all (its own alone left a
  // seam where two boxes of a blast meet).
  uint fires[8];uint burning=0u;
  for(uint b=0u;b<boxes;++b)
    if(any(greaterThan(frame.flowBoxes[b*5u+3u].rgb,vec3(0))))fires[burning++]=b;
  for(uint h=0u;h<hit&&transmittance>1e-3;++h) {
    uint b=order[h];
    float sigma=abs(frame.flowMedia[b].x)*metersPerUnit; // per world unit at density 1
    vec3 albedo=unpackUnorm4x8(floatBitsToUint(frame.flowMedia[b].y)).rgb;
    float soot=frame.flowMedia[b].z*metersPerUnit*.5/max(uintBitsToFloat(frame.flowConfig.z),1e-3);
    bool marked=frame.flowMedia[b].x<0; // its heat is how dark the smoke is
    float t0,t1;
    flowClip(b,origin,direction,far,t0,t1);
    vec3 lo=frame.flowBoxes[b*5u].xyz;
    uvec3 n=flowDims(b);
    uint first=floatBitsToUint(frame.flowBoxes[b*5u+2u].y);
    FlowCells cells=flowBricks(first);
    float cellSize=(frame.flowBoxes[b*5u+1u].x-lo.x)/float(n.x*8u);
    float contrast=unpackUnorm2x16(floatBitsToUint(frame.flowBoxes[b*5u+3u].w)).x*8;
    // A cell a step, or what a pixel covers where that is more.
    float dt=max(max(cellSize,t0*.002),(t1-t0)/float(most));
    vec3 perCell=direction/cellSize;
    vec3 start=(origin-lo)/cellSize;
    vec3 towards=step(vec3(0),direction)*8.;
    float sunVisible=-1; // the scene's shadow: the sun map's (every 8th smoke sample), else one ray at the first smoke
    float skyVisible=-1;
    vec3 sky=vec3(0),lamps=vec3(0); // the scene's (every 8th smoke sample)
    uint taken=0u;
    float t=t0+jitter*dt;
    for(uint i=0u;i<most*2u&&t<t1;++i) {
      vec3 q=start+perCell*t;
      ivec3 brick=clamp(ivec3(floor(q))>>3,ivec3(0),ivec3(n)-1);
      uint word=flowBrick(first,n,brick);
      if(word==0u) {
        // Nothing here or beside: on to where the ray leaves the brick.
        vec3 leave=(vec3(brick*8)+towards-q)/(perCell+(1-abs(sign(perCell)))*1e-12);
        leave=mix(leave,vec3(1e30),lessThan(abs(perCell),vec3(1e-9)));
        t+=max(ceil(min(leave.x,min(leave.y,leave.z))/dt),1.)*dt;
        continue;
      }
      vec3 p=origin+direction*t;
      // Behind most of the smoke a longer step hides as well as it did there.
      float step_=transmittance<.3?2*dt:dt;
      t+=step_;
      // A triangle distribution, by the inverse of its integral: with the
      // cell's own width it makes the quadratic B-spline.
      vec3 u=fract(offsets+float(i)*vec3(.8191725,.6710436,.5497005))*2-1;
      vec3 shift=sign(u)*(1-sqrt(1-abs(u)));
      // That cell and the one mirrored through q: across a gradient the two err
      // by as much either way, and most of the noise is gone.
      vec2 a,b2,litA,litB;
      bool some=flowCell(cells,first,n,contrast,brick,word,ivec3(floor(q+shift)),a,litA);
      if(!flowCell(cells,first,n,contrast,brick,word,ivec3(floor(q-shift)),b2,litB)&&!some)continue;
      float smoke=(a.x+b2.x)*.5;
      vec2 lit=smoke>0?(litA*a.x+litB*b2.x)/(a.x+b2.x):vec2(1);
      float segment=1-exp(-smoke*sigma*step_);
      vec3 emitted=marked?vec3(0):(flowEmission(a.y)+flowEmission(b2.y))*(.5*step_*metersPerUnit);
      vec3 tint=marked?albedo*(1-.95*(a.y*a.x+b2.y*b2.x)/max(a.x+b2.x,1e-6)):albedo;
      // Light that scatters many times in white smoke: what leaves a cloud of
      // this albedo over what leaves it after one, and the way in through its
      // own shadow the longer. (Dust and soot take up nearly all of it.)
      if(marked){tint/=1-.72*tint;lit=sqrt(lit);}
      vec3 scattered=vec3(0);
      if(segment>1e-4) {
        if((taken&7u)==0u) {
          if(sunMap)sunVisible=rasterSunLit(sunFirst,frame.volumeFrame.y,p,sunVisible<0?1:sunVisible);
          else if(sunVisible<0) {
            // Somewhere in the smoke's first metre and a half, and the sun a little
            // aside: a wall's shadow through a cloud has no edge.
            vec3 aside=(offsets.zxy-.5)*.08,within=p+direction*min(offsets.x*1.5/metersPerUnit,max(t1-t,0.));
            sunVisible=volumeShaftBlocked(within,normalize(toSun+aside),1e30,true)?0:cloudShadow(within);
          }
          if(!flowSceneLight(p,sunVisible,sky,lamps)) {
            if(skyVisible<0)skyVisible=volumeShaftBlocked(p,up,1e30,true)?0:1;
            sky=openSky*skyVisible;
          }
        }
        ++taken;
        // (The lamps' light dimmed by the smoke as the sky's is: from outside it.)
        // Light scattered again and again reaches deeper than light scattered
        // once, and from every side: each further turn as if the smoke was half
        // as thick (Wrenninge's octaves). One turn alone drew every fold with a
        // shadow as sharp and black as a solid's.
        // (Its darkest is stored as none at all, and is e^-5.)
        lit=max(lit,vec2(.0067));
        vec2 deep=sqrt(lit),deeper=sqrt(deep);
        vec2 through=marked?lit:.4*lit+.35*deep+.25*deeper;
        scattered=sun*(sunVisible*through.x)+(sky+lamps)*(through.y*.0795775);
        for(uint f=0u;f<burning;++f) {
          // The fire's power from its middle, by the inverse square no nearer
          // than its spread, through its box's mean smoke.
          uint of=fires[f];
          vec4 fire=frame.flowBoxes[of*5u+3u]; // power (rgb)
          vec4 glow=frame.flowBoxes[of*5u+4u]; // centre, spread
          float mean=unpackUnorm2x16(floatBitsToUint(fire.w)).y*16;
          float spread=max(glow.w,cellSize)*metersPerUnit,d=length(p-glow.xyz)*metersPerUnit;
          float reach=max(d,spread);
          scattered+=fire.rgb*(exp(-abs(frame.flowMedia[of].x)*mean*max(d-spread,0.))/(157.91367*reach*reach)); // (4 pi)^2
        }
      }
      // The emission is the fire's own, unattenuated within its step.
      // (Not so in a large one, by its soot.)
      float hidden=soot*(a.y+b2.y)*step_;
      if(hidden>1e-3)emitted*=(1-exp(-hidden))/hidden;
      light+=transmittance*(emitted+tint*segment*scattered*12.566371);
      float kept=(1-segment)*exp(-hidden);
      flowTaken+=transmittance*(1-kept)*vec3(1,t,t*t);
      transmittance*=kept;
      if(transmittance<1e-3)break;
    }
  }
}
