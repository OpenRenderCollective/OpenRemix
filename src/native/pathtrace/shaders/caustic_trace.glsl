// The passes that fill the caustic maps (caustics.glsl).
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticSums { uvec4 data[]; }; // fixed point: gain, gain-weighted depth
const float causticUnit=4096,causticDepthBias=2,causticDepthLimit=60;
#ifdef CAUSTIC_TRACE_PASS
bool causticSurface(CausticTile tile,uint surface) {
  return surface-tile.range.x<tile.range.y&&(tile.v.w==-1||(surfaces[surface].state.w&8u)!=0u);
}
// The body's own nearest surface from inside it: both faces of every
// triangle, whatever culls or covers them for other rays.
void causticInside(accelerationStructureEXT scene,CausticTile tile,vec3 origin,vec3 direction,float minimum,inout Intersection x) {
  rayQueryEXT query;
  rayQueryInitializeEXT(query,scene,gl_RayFlagsNoOpaqueEXT,0xffu,origin,minimum,direction,x.t);
  while(rayQueryProceedEXT(query)) {
    if(rayQueryGetIntersectionTypeEXT(query,false)!=gl_RayQueryCandidateIntersectionTriangleEXT)continue;
    if(causticSurface(tile,rayQueryGetIntersectionInstanceCustomIndexEXT(query,false)+rayQueryGetIntersectionGeometryIndexEXT(query,false)))
      rayQueryConfirmIntersectionEXT(query);
  }
  if(rayQueryGetIntersectionTypeEXT(query,true)==gl_RayQueryCommittedIntersectionNoneEXT)return;
  x.t=rayQueryGetIntersectionTEXT(query,true);
  x.surface=rayQueryGetIntersectionInstanceCustomIndexEXT(query,true)+rayQueryGetIntersectionGeometryIndexEXT(query,true);
  x.primitive=rayQueryGetIntersectionPrimitiveIndexEXT(query,true);
  x.bary=rayQueryGetIntersectionBarycentricsEXT(query,true);
  x.model=rayQueryGetIntersectionObjectToWorldEXT(query,true);
}
// The shading normal facing the ray, bumps included, and the face's.
vec3 causticNormal(Surface s,Intersection x,vec3 direction,out vec3 face) {
  uint tri=x.primitive*3;
  Vertex a=s.vertices.v[s.indices.i[tri]],b=s.vertices.v[s.indices.i[tri+1]],c=s.vertices.v[s.indices.i[tri+2]];
  vec3 e1=x.model*vec4(b.position.xyz-a.position.xyz,0),e2=x.model*vec4(c.position.xyz-a.position.xyz,0);
  face=normalize(cross(e1,e2));
  if(dot(face,direction)>0)face=-face;
  vec3 w=vec3(1-x.bary.x-x.bary.y,x.bary);
  vec3 n=shadingNormal(transpose(inverse(mat3(x.model)))*(vertexNormal(a)*w.x+vertexNormal(b)*w.y+vertexNormal(c)*w.z),face,-direction);
  if(s.pbrTextures.z==0)return n;
  return materialNormal(s,a.uv.xy*w.x+b.uv.xy*w.y+c.uv.xy*w.z,materialBasis(n,e1,e2,b.uv.xy-a.uv.xy,c.uv.xy-a.uv.xy),-direction);
}
// A traced tile's sums: every slot has room for the largest tile's.
uint causticSum(uint slot,uint size,ivec2 q) { return slot*causticMirrorSize*causticMirrorSize+uint(q.y)*size+uint(q.x); }
void causticAdd(CausticSums sums,uint at,vec3 w,float depth) {
  uvec4 fixedPoint=uvec4(vec4(w,dot(w,vec3(1./3))*(depth+causticDepthBias))*causticUnit+random());
  atomicAdd(sums.data[at].x,fixedPoint.x);atomicAdd(sums.data[at].y,fixedPoint.y);
  atomicAdd(sums.data[at].z,fixedPoint.z);atomicAdd(sums.data[at].w,fixedPoint.w);
}
// Where a point is in a glass body's tile across the sun, and the share of the
// light there it holds.
float causticHeld(CausticMap map,CausticTile tile,vec3 p,out vec2 texel,out float depth) {
  vec3 d=p-tile.center.xyz;
  float size=float(map.counts.w);
  texel=(vec2(dot(d,tile.u.xyz),dot(d,tile.v.xyz))/tile.center.w*.5+.5)*size-.5;
  depth=dot(d,frame.lightDirection.xyz)/uintBitsToFloat(tile.range.w);
  if(depth>causticDepthLimit||depth<-1)return 0;
  // Out over the tile's last tenth, so that its edge does not show.
  vec2 rim=smoothstep(vec2(0),vec2(.1*size),min(texel,size-1-texel));
  return rim.x*rim.y;
}
void causticSplat(CausticMap map,uint slot,CausticTile tile,vec3 p,vec3 weight) {
  int size=int(map.counts.w);
  vec2 texel;float depth;
  weight*=causticHeld(map,tile,p,texel,depth);
  if(all(equal(weight,vec3(0))))return;
  ivec2 nearestTexel=ivec2(floor(texel+.5));
  if(all(greaterThanEqual(nearestTexel,ivec2(0)))&&all(lessThan(nearestTexel,ivec2(size)))) {
    uvec2 stored=map.texels[causticFirstTexel(map,map.work[slot])+uint(nearestTexel.y*size+nearestTexel.x)];
    if(stored.x!=0u) {
      atomicAdd(map.shifts[slot].x,64);
      atomicAdd(map.shifts[slot].y,int(round(clamp(depth-unpackHalf2x16(stored.y).y,-4.,4.)*64)));
    }
  }
  // A cubic B-spline over 4x4 texels: smooth, and its weights sum to one.
  vec2 base=floor(texel),f=texel-base,g=1-f;
  vec2 k[4]=vec2[4](g*g*g/6,(4-6*f*f+3*f*f*f)/6,(4-6*g*g+3*g*g*g)/6,f*f*f/6);
  CausticSums sums=CausticSums(map.sums);
  for(int y=0;y<4;++y)for(int x=0;x<4;++x) {
    ivec2 q=ivec2(base)+ivec2(x-1,y-1);
    if(any(lessThan(q,ivec2(0)))||any(greaterThanEqual(q,ivec2(size))))continue;
    vec3 w=min(weight*k[x].x*k[y].y,vec3(64));
    causticAdd(sums,causticSum(slot,uint(size),q),w,depth);
  }
}
// Light into a tile of all directions, by the one from the body it lands in.
// weight: its share of the light over a square texel of the unfolded map.
void causticMirrorSplat(CausticMap map,uint slot,CausticTile tile,vec3 p,vec3 weight) {
  vec3 d=(p-tile.center.xyz)/uintBitsToFloat(tile.range.w);
  float far=length(d);
  if(far<.02||far>causticDepthLimit)return;
  const int size=int(causticMirrorSize);
  float unfolded=length(d/(abs(d.x)+abs(d.y)+abs(d.z)));
  weight*=unfolded*unfolded*unfolded;
  vec2 texel=(causticOctahedron(d)*.5+.5)*float(size)-.5,base=floor(texel),f=texel-base,g=1-f;
  ivec2 at=causticFold(ivec2(floor(texel+.5)),size);
  uvec2 stored=map.texels[causticFirstTexel(map,map.work[slot])+uint(at.y*size+at.x)];
  if(stored.x!=0u) {
    atomicAdd(map.shifts[slot].x,64);
    atomicAdd(map.shifts[slot].y,int(round(clamp((far-unpackHalf2x16(stored.y).y)/far,-4.,4.)*64)));
  }
  vec2 k[4]=vec2[4](g*g*g/6,(4-6*f*f+3*f*f*f)/6,(4-6*g*g+3*g*g*g)/6,f*f*f/6);
  CausticSums sums=CausticSums(map.sums);
  for(int y=0;y<4;++y)for(int x=0;x<4;++x)
    causticAdd(sums,causticSum(slot,uint(size),causticFold(ivec2(base)+ivec2(x-1,y-1),size)),min(weight*k[x].x*k[y].y,vec3(64)),far);
}
// Light through a surface that is not the body's: false where it stops.
bool causticPasses(Surface s,Intersection x,vec3 face,vec3 direction,inout vec3 weight) {
  if((s.state.w&2u)==0u)return false;
  vec4 color=albedo(s,x.primitive,x.bary);
  if(!blendedAtAlpha(s,color.a))return false;
  if(!additiveSurface(s))weight*=sheetTransmission(s,color,x.primitive,x.bary,abs(dot(face,direction)),x.t);
  return true;
}
float causticIndex(Surface s) {
  const bool sheet=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
  float ior=sheet?SheetMaterials(frame.sheetMaterials).data[s.textureState.x].parameters.x
                 :s.pbr.w!=0?unpackHalf2x16(floatBitsToUint(s.pbr.w)).x:1.5;
  return ior>1?ior:1.5;
}
// A ray from where it meets the body (x), bent at every surface of the body, to
// the first opaque surface behind: false if it reaches none. colour: the one it
// stands for where the glass disperses (weight keeps that alone), 3 for all;
// band: where in its colour's band it is (dispersedIndex).
bool causticFollow(CausticMap map,CausticTile tile,Intersection x,vec3 origin,vec3 direction,uint colour,float band,inout vec3 weight,out vec3 landing) {
  float radius=uintBitsToFloat(tile.range.w);
  bool inside=false;
  landing=vec3(0);
  if(colour<3u)weight*=vec3(equal(uvec3(0u,1u,2u),uvec3(colour)));
  for(uint step=0u;step<12u;++step) {
    if(inside) {
      x.t=4*radius;x.surface=~0u;x.primitive=0u;x.bary=vec2(0);x.model=mat4x3(1);x.wound=0;
      if((frame.target.z&1u)!=0u)causticInside(staticScene,tile,origin,direction,1e-3*radius,x);
      if((frame.target.z&2u)!=0u)causticInside(dynamicScene,tile,origin,direction,1e-3*radius,x);
      if(x.surface==~0u){inside=false;continue;} // out through a gap in the mesh
    } else if(step>0u) {
      x=nearest(origin,direction,causticDepthLimit*radius,1e-3*radius);
      if(x.surface==~0u)return false;
    }
    Surface s=surfaces[x.surface];
    s.indices=s.traceIndices;
    vec3 face,n=causticNormal(s,x,direction,face),p=origin+direction*x.t;
    if(!causticSurface(tile,x.surface)) {
      landing=p;
      if(!causticPasses(s,x,face,direction,weight))return true;
      origin=offsetRay(p,-face);
      continue;
    }
    vec4 color=albedo(s,x.primitive,x.bary);
    const bool sheet=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
    float density=s.pbr.w!=0?unpackHalf2x16(floatBitsToUint(s.pbr.w)).y:0;
    float ior=causticIndex(s);
    if(colour<3u) {
      vec3 only;
      ior=dispersedIndex(ior,causticSpread(map,s,ior),colour,band,only);
    }
    if(inside&&!sheet&&density>0)weight*=bodyTransmittance(color.rgb,x.t,density);
    float eta=inside?ior:1/ior,cosine=clamp(-dot(n,direction),0.,1.);
    float reflected=causticFresnel(cosine,eta);
    if(reflected>=1) {
      if(!inside)return false;
      direction=reflect(direction,n);
      origin=p;
      continue;
    }
    // A thin wall's colour is its sheet's, once a crossing (Fresnel included).
    weight*=sheet?sheetTransmission(s,color,x.primitive,x.bary,cosine,x.t):vec3(1-reflected);
    direction=normalize(refract(direction,n,eta));
    inside=!inside;
    origin=inside?p:offsetRay(p,-face);
  }
  return false;
}
// A ray from where it meets a metal body (x), reflected there and wherever it
// meets smooth metal of the body again, to the surface it lands on.
void causticReflect(CausticMap map,uint slot,CausticTile tile,Intersection x,vec3 origin,vec3 direction,vec3 weight) {
  float radius=uintBitsToFloat(tile.range.w);
  bool reflected=false;
  for(uint step=0u;step<10u;++step) {
    Surface s=surfaces[x.surface];
    s.indices=s.traceIndices;
    vec3 face,n=causticNormal(s,x,direction,face),p=origin+direction*x.t;
    float share=0;vec3 colour=vec3(0);vec2 rm=vec2(1,0);
    if(causticSurface(tile,x.surface)&&s.pbr.z!=0&&(s.state.w&8u)==0u) {
      uint tri=x.primitive*3;
      vec3 w=vec3(1-x.bary.x-x.bary.y,x.bary);
      vec2 uv=s.vertices.v[s.indices.i[tri]].uv.xy*w.x+s.vertices.v[s.indices.i[tri+1]].uv.xy*w.y+s.vertices.v[s.indices.i[tri+2]].uv.xy*w.z;
      colour=albedo(s,x.primitive,x.bary).rgb;
      rm=materialParameters(s,uv,colour);
      share=causticMetal(rm);
    }
    if(share<=0) {
      // What lands on the body's dull parts at once is the sun's own light.
      if(causticPasses(s,x,face,direction,weight))origin=offsetRay(p,-face);
      else {
        if(reflected)causticMirrorSplat(map,slot,tile,p,weight);
        return;
      }
    } else {
      vec4 metal=materialMetal(s);
      vec3 f0=metal.w>0?metal.rgb:colour;
      float alpha=max(.001,rm.x*rm.x);
      mat3 basis=shadingBasis(n);
      vec3 wo=transpose(basis)*-direction;
      if(wo.z<=0)return;
      vec3 wi=sampleGgx(wo,alpha,vec2(random(),random()));
      direction=normalize(basis*wi);
      if(wi.z<=0||dot(direction,face)<=0)return;
      vec3 h=normalize(wi+wo);
      weight*=share*(f0+(1-f0)*pow(1-clamp(dot(wo,h),0.,1.),5))*(ggxG2(wi.z,wo.z,alpha)/ggxG1(wo.z,alpha));
      reflected=true;
      origin=offsetRay(p,face);
    }
    x=nearest(origin,direction,causticDepthLimit*radius,0.);
    if(x.surface==~0u)return;
  }
}
// One ray of the sun, from the grid across a body, through it or off it.
void causticTrace(uint index) {
  CausticMap map=CausticMap(frame.causticMap);
  uint side=map.counts.z,slot=index/(side*side);
  if(slot>=map.counts.y)return;
  CausticTile tile=map.tiles[map.work[slot]];
  if(tile.range.y==0u)return;
  rng=hash(index^hash(frame.config.z^0x63617573u));
  uvec2 cell=uvec2(index%side,(index/side)%side);
  // The grid moves as a whole from frame to frame (R2), so the frames a tile
  // averages fill in between its rays evenly.
  vec2 at=(vec2(cell)+fract(.5+float(frame.config.z&0xffffu)*vec2(.7548776662,.5698402910)))/float(side)*2-1;
  float radius=uintBitsToFloat(tile.range.w);
  float turn=6.28318530718*random(),wide=frame.sun.x*sqrt(random());
  vec3 direction=normalize(frame.lightDirection.xyz+wide*(cos(turn)*tile.u.xyz+sin(turn)*tile.v.xyz));
  vec3 origin=tile.center.xyz+at.x*tile.u.w*tile.u.xyz+at.y*tile.u.w*tile.v.xyz-direction*radius*1.01;
  // The rays' share of the light over a texel's.
  const bool around=tile.v.w<0;
  float texel=around?2*tile.u.w/float(causticMirrorSize):2*tile.center.w/float(map.counts.w);
  vec3 weight=vec3(4*tile.u.w*tile.u.w/(float(side*side)*texel*texel));
  // Blended layers too: the body is one, and shadow rays may leave them out.
  traceMask=shadowMask()|causticInstanceMask;
  uvGradX=uvGradY=vec2(0);
  Intersection x;
  Surface s;
  bool met=false;
  for(uint step=0u;step<8u;++step) {
    // Only as far as the body reaches. Light that never meets it is the
    // shadow rays'.
    x=nearest(origin,direction,2.02*radius,0.);
    if(x.surface==~0u)return;
    s=surfaces[x.surface];
    s.indices=s.traceIndices;
    vec3 face;
    causticNormal(s,x,direction,face);
    vec3 p=origin+direction*x.t;
    met=causticSurface(tile,x.surface);
    if(met) {
      // What reaches the body here: nothing in shadow, and no light another
      // body's map carries (its own rays bring that one through this body).
      causticShadows=true;
      weight*=shadow(offsetRay(p,face),-direction);
      causticShadows=false;
      break;
    }
    if(!causticPasses(s,x,face,direction,weight))return;
    origin=offsetRay(p,-face);
  }
  if(!met||all(lessThanEqual(weight,vec3(0))))return;
  if(tile.v.w==-1){causticReflect(map,slot,tile,x,origin,direction,weight);return;}
  // Where the glass disperses, each ray parts into all three colours: one
  // colour a ray showed as coloured specks where few land, as behind a body
  // that moves, whose tile has few frames to average.
  // Its wavelengths are evenly spread over the rays beside it and the frames.
  bool disperses=causticSpread(map,s,causticIndex(s))>0;
  float band=fract(dot(vec2(cell),vec2(.7548776662,.5698402910))+float(frame.config.z&0xffffu)*.6180339887);
  // While it moves each colour takes two, half its band apart: few frames
  // average them, and one showed as specks.
  uint halves=disperses&&(tile.range.z&0xffffu)<16u?2u:1u;
  weight/=float(halves);
  for(uint part=disperses?0u:3u;part<(disperses?3u*halves:4u);++part) {
    uint colour=disperses?part%3u:3u;
    vec3 through=weight,landing;
    if(causticFollow(map,tile,x,origin,direction,colour,fract(band+.5*float(part/3u)),through,landing)) {
      if(!around){causticSplat(map,slot,tile,landing,through);continue;}
      vec2 at;float depth; // only what the body's other tile does not hold
      causticMirrorSplat(map,slot,tile,landing,through*(1-causticHeld(map,tile,landing,at,depth)));
    }
  }
}
#endif
#ifdef CAUSTIC_RESOLVE_PASS
void causticResolve(uint index) {
  CausticMap map=CausticMap(frame.causticMap);
  uint slot=index/(causticMirrorSize*causticMirrorSize),texel=index%(causticMirrorSize*causticMirrorSize);
  if(slot>=map.counts.y)return;
  uint tile=map.work[slot],size=causticSize(map,tile),at=causticFirstTexel(map,tile)+texel;
  if(texel>=size*size)return;
  // What the light falls on moved (the mean depth it lands at, so uneven
  // ground keeps its history): the tile begins anew, as the old light, however
  // bright, would hold its depth back.
  uint history=map.tiles[tile].range.z&0xffffu,update=map.tiles[tile].range.z>>16;
  ivec2 shift=map.shifts[slot];
  if(history==0u||abs(shift.y)*25>shift.x) {
    history=0u;
    map.starts[tile]=update; // (the same from every invocation)
  } else {
    uint age=(update-map.starts[tile])&0xffffu;
    if(age>2048u)map.starts[tile]=(update-1024u)&0xffffu; // before the counter wraps; still past any history
    history=min(history,age);
  }
  float share=1/float(history+1u);
  vec4 sum=vec4(CausticSums(map.sums).data[index])/causticUnit;
  float light=dot(sum.rgb,vec3(1./3)),depth=light>0?sum.w/light-causticDepthBias:0;
  vec3 gain=sum.rgb;
  if(share<1) {
    vec2 rg=unpackHalf2x16(map.texels[at].x),bd=unpackHalf2x16(map.texels[at].y);
    vec3 before=vec3(rg,bd.x);
    float a=light*share,b=dot(before,vec3(1./3))*(1-share);
    depth=a+b>0?(depth*a+bd.y*b)/(a+b):0;
    gain=mix(before,gain,share);
  }
  gain=min(gain,vec3(tile<causticGlassTiles?1000:60000));
  map.texels[at]=uvec2(packHalf2x16(gain.rg),packHalf2x16(vec2(gain.b,depth)));
}
#endif
