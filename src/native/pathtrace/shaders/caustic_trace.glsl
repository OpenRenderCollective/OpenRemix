// The passes of the light glass, water and metal throw (caustics.glsl):
// causticTrace sends the sun's rays through the casters and notes where they
// land, causticReceive what each pixel shows, causticSplat lights the pixels.
//
// A landing: position, normal (octahedral); the light in it (the sun's
// irradiance times the area), and its spread on the surface: the matrix M of
// the ellipse q' M^-1 q = 1 it covers, along the normal's basis (shadingBasis).
struct CausticLanding { uvec4 place; vec4 light; vec4 spread; }; // light.w, spread: M's xx, yy, xy
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticLandings { CausticLanding data[]; };
#ifdef CAUSTIC_TRACE_PASS
const float causticReach=1e5;
// A ray with the two beside it in its grid (ray differentials, Igehy 1999): how
// its point and its direction change from one to the next, each way. What lies
// between them when it lands is what the ray lights, so rays side by side cover
// a surface without gaps however far the light spreads, and sharply where it
// is focused.
struct CausticBeam { vec3 o,d; mat2x3 p,q; vec3 light; float blur; };
vec3 causticBend(vec3 d,vec3 n,float eta) { return eta==0?reflect(d,n):refract(d,n,eta); }
// The surface where the beam meets it: its shading normal toward the ray and how
// that changes between the rays, the face's, the map coordinates.
struct CausticSurface { vec3 p,n,face; mat2x3 bend; vec2 uv; Surface s; };
CausticSurface causticMeet(Intersection x,inout CausticBeam b) {
  CausticSurface m;
  m.s=surfaces[x.surface];m.s.indices=m.s.traceIndices;
  uint tri=x.primitive*3;
  Vertex va=m.s.vertices.v[m.s.indices.i[tri]],vb=m.s.vertices.v[m.s.indices.i[tri+1]],vc=m.s.vertices.v[m.s.indices.i[tri+2]];
  vec3 e1=x.model*vec4(vb.position.xyz-va.position.xyz,0),e2=x.model*vec4(vc.position.xyz-va.position.xyz,0),wide=cross(e1,e2);
  float area2=max(dot(wide,wide),1e-30);
  m.face=wide/sqrt(area2);
  if(dot(m.face,b.d)>0)m.face=-m.face;
  m.p=b.o+b.d*x.t;
  // The rays beside it go on to the same plane.
  float into=min(dot(b.d,m.face),-1e-3);
  for(int i=0;i<2;++i) {
    vec3 q=b.p[i]+x.t*b.q[i];
    b.p[i]=q-b.d*(dot(q,m.face)/into);
  }
  mat3 toWorld=transpose(inverse(mat3(x.model)));
  vec3 na=toWorld*vertexNormal(va),nb=toWorld*vertexNormal(vb),nc=toWorld*vertexNormal(vc);
  vec2 ub=vb.uv.xy-va.uv.xy,uc=vc.uv.xy-va.uv.xy;
  m.uv=va.uv.xy+x.bary.x*ub+x.bary.y*uc;
  mat2 along; // barycentrics from one ray to the next
  for(int i=0;i<2;++i)along[i]=vec2(dot(cross(b.p[i],e2),wide),dot(cross(e1,b.p[i]),wide))/area2;
  bool mapped=m.s.pbrTextures.z!=0;
  if(mapped){uvGradX=(ub*along[0].x+uc*along[0].y)*m.s.uv.xy;uvGradY=(ub*along[1].x+uc*along[1].y)*m.s.uv.xy;}
  // Smooth normals between the corners, bumps by the map: a step toward each
  // ray beside it, a short one where that is far.
  vec3 normals[3];float steps[2];
  for(int i=0;i<3;++i) {
    vec2 at=x.bary;
    if(i>0){steps[i-1]=min(1.,.5/max(max(abs(along[i-1].x),abs(along[i-1].y)),1e-6));at+=along[i-1]*steps[i-1];}
    vec3 n=na*(1-at.x-at.y)+nb*at.x+nc*at.y;
    n=dot(n,n)>1e-12?normalize(n):m.face;
    if(dot(n,m.face)<0)n=-n;
    if(mapped)n=materialNormal(m.s,va.uv.xy+at.x*ub+at.y*uc,materialBasis(n,e1,e2,ub,uc),-b.d);
    normals[i]=n;
  }
  uvGradX=uvGradY=vec2(0);
  for(int i=0;i<2;++i)m.bend[i]=(normals[i+1]-normals[0])/steps[i];
  // (Seen from behind, as at the rim of a coarse ball, it takes the nearest it may.)
  m.n=dot(normals[0],b.d)<-1e-3?normals[0]:normalize(normals[0]-(dot(normals[0],b.d)+2e-3)*b.d);
  return m;
}
// Turns the beam at the surface. eta: 0 where it is reflected.
void causticTurn(CausticSurface m,vec3 n,float eta,inout CausticBeam b) {
  vec3 d=normalize(causticBend(b.d,n,eta));
  for(int i=0;i<2;++i) {
    float h=min(1.,.1/max(max(length(b.q[i]),length(m.bend[i])),1e-9));
    vec3 beside=causticBend(normalize(b.d+h*b.q[i]),normalize(n+h*m.bend[i]),eta);
    b.q[i]=dot(beside,beside)>0?(normalize(beside)-d)/h:vec3(0);
  }
  b.d=d;
}
// The nearest surface from inside a body that bends light: its own from either
// side, whatever culls it for other rays, and what stands in it.
Intersection causticInside(vec3 origin,vec3 direction,float least) {
  Intersection x;x.t=causticReach;x.surface=~0u;x.primitive=0u;x.bary=vec2(0);x.model=mat4x3(1);x.wound=0;
#ifndef SOFTWARE_RAY_QUERY
  for(uint k=1u;k<=2u;++k) {
    if((frame.target.z&k)==0u)continue;
    rayQueryEXT query;
    if(k==1u)rayQueryInitializeEXT(query,staticScene,gl_RayFlagsNoneEXT,traceMask,origin,least,direction,x.t);
    else rayQueryInitializeEXT(query,dynamicScene,gl_RayFlagsNoneEXT,traceMask,origin,least,direction,x.t);
    while(rayQueryProceedEXT(query)) {
      if(rayQueryGetIntersectionTypeEXT(query,false)!=gl_RayQueryCandidateIntersectionTriangleEXT)continue;
      Surface s=surfaces[rayQueryGetIntersectionInstanceCustomIndexEXT(query,false)+rayQueryGetIntersectionGeometryIndexEXT(query,false)];
      s.indices=s.traceIndices;
      if((s.state.w&causticRefracts)!=0u||
         (((s.state.w&4u)!=0u||rayQueryGetIntersectionFrontFaceEXT(query,false))&&
          acceptCandidate(s,rayQueryGetIntersectionPrimitiveIndexEXT(query,false),rayQueryGetIntersectionBarycentricsEXT(query,false))))
        rayQueryConfirmIntersectionEXT(query);
    }
    if(rayQueryGetIntersectionTypeEXT(query,true)==gl_RayQueryCommittedIntersectionNoneEXT)continue;
    x.t=rayQueryGetIntersectionTEXT(query,true);
    x.surface=rayQueryGetIntersectionInstanceCustomIndexEXT(query,true)+rayQueryGetIntersectionGeometryIndexEXT(query,true);
    x.primitive=rayQueryGetIntersectionPrimitiveIndexEXT(query,true);
    x.bary=rayQueryGetIntersectionBarycentricsEXT(query,true);
    x.model=rayQueryGetIntersectionObjectToWorldEXT(query,true);
  }
#endif
  return x;
}
float causticIndex(Surface s) {
  const bool sheet=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
  float ior=sheet?SheetMaterials(frame.sheetMaterials).data[s.textureState.x].parameters.x
                 :(s.state.w&8u)!=0u&&s.pbr.w!=0?unpackHalf2x16(floatBitsToUint(s.pbr.w)).x:1.5;
  return ior>1?ior:1.5;
}
// The index's spread by wavelength (dispersedIndex): the material's own, or the
// setting's for one without (1: an index of 1.5 spread over an eighth).
float causticSpread(Surface s,float ior,float setting) { return max(unpackHalf2x16(s.layers3.z).y,setting*(ior-1)*.25); }
// Notes where the beam lands.
void causticLand(CausticLandings landings,uint index,CausticSurface m,CausticBeam b,float traveled) {
  mat3 basis=shadingBasis(m.face);
  // The ellipse the grid's cells there overlap by half with, never less than a
  // pixel, and as wide as a rough surface on the way makes it.
  float pixel=causticPixelSize(m.p),least=.8*pixel+b.blur*traveled;
  vec3 spread=vec3(least*least,least*least,0);
  float widest=max(64*pixel,2*least);
  for(int i=0;i<2;++i) {
    vec2 a=1.4*vec2(dot(b.p[i],basis[0]),dot(b.p[i],basis[1]));
    a*=min(1.,widest/max(length(a),1e-20));
    spread+=vec3(a*a,a.x*a.y);
  }
  CausticLanding l;
  l.place=uvec4(floatBitsToUint(m.p),packOctahedral(m.face));
  l.light=vec4(b.light,spread.x);
  l.spread=vec4(spread.y,spread.z,0,0);
  landings.data[index]=l;
}
void causticTrace(uint index) {
  CausticFrame c=CausticFrame(frame.causticMap);
  if(index>=c.counts.y)return;
  CausticLandings landings=CausticLandings(c.landings);
  landings.data[index].light=vec4(0);
  // Its caster: the last that starts at or before it.
  uint low=0u,high=c.counts.x-1u;
  while(low<high){uint middle=(low+high+1u)>>1;if(CausticCasters(c.casters).data[middle].rays.x<=index)low=middle;else high=middle-1u;}
  CausticCaster source=CausticCasters(c.casters).data[low];
  uint own=index-source.rays.x;
  if(own>=source.rays.y*source.rays.z)return;
  rng=hash(index^hash(frame.config.z^0x63617573u));
  uvec2 cell=uvec2(own%source.rays.y,own/source.rays.y);
  // The grid moves as a whole from frame to frame (R2): its rays stay evenly apart.
  vec2 at=(vec2(cell)+fract(.5+float(frame.config.z&0xffffu)*vec2(.7548776662,.5698402910)))/vec2(source.rays.yz);
  // Over the window the rays are the denser the nearer to the camera: evenly over the angle.
  vec2 angle=source.area.xy+at*source.area.zw,stretch=c.window.x/(cos(angle)*cos(angle))*source.area.zw/vec2(source.rays.yz);
  vec2 q=vec2(c.u.w,c.v.w)+c.window.x*tan(angle);
  vec3 sun=frame.lightDirection.xyz;
  float radius=source.center.w;
  CausticBeam b;
  b.d=sun;
  b.o=q.x*c.u.xyz+q.y*c.v.xyz+sun*(dot(source.center.xyz,sun)-1.01*radius);
  b.p=mat2x3(c.u.xyz*stretch.x,c.v.xyz*stretch.y);b.q=mat2x3(vec3(0),vec3(0));
  b.light=vec3(stretch.x*stretch.y);b.blur=0;
  traceMask=shadowMask()|blendedInstanceMask;
  uvGradX=uvGradY=vec2(0);
  // The rays a body reflects are a grid of their own (mirrors), as are each colour's (once: a flat or a
  // metal one, which reflects them where they first meet it).
  const bool mirrors=(source.rays.w&4u)!=0u,once=(source.rays.w&8u)!=0u;
  bool started=false,inside=false,turned=false,mirrored=false;
  uint colour=source.rays.w&3u;
  vec3 medium=vec3(1);float density=0;
  float band=fract(dot(vec2(cell),vec2(.7548776662,.5698402910))+float(frame.config.z&0xffffu)*.6180339887),traveled=0;
  for(uint step=0u;step<20u;++step) {
    Intersection x;
    if(inside)x=causticInside(b.o,b.d,min(1e-3*radius,2.5e-4*c.window.x));
    else x=nearest(b.o,b.d,started?causticReach:2.05*radius,0.);
    if(x.surface==~0u) {
      if(!inside)return;
      inside=false;continue; // out through a gap in the mesh
    }
    CausticSurface m=causticMeet(x,b);
    if(turned)traveled+=x.t;
    uint flags=m.s.state.w;
    vec4 color=albedo(m.s,x.primitive,x.bary);
    const bool through=blendedAtAlpha(m.s,color.a);
    if(!started) {
      // What the sun meets first within the body's bounds is the body, or something in front of it.
      if(x.surface-source.range.x<source.range.y&&(flags&(causticRefracts|causticReflects))!=0u) {
        started=true;
        // From anywhere on the sun's disc, but to this very point: the rays stay evenly apart.
        float turn=6.28318530718*random(),wide=frame.sun.x*sqrt(random());
        vec3 tilted=normalize(sun+wide*(cos(turn)*c.u.xyz+sin(turn)*c.v.xyz));
        if(dot(tilted,m.face)<-1e-3&&dot(tilted,m.n)<-1e-3)b.d=tilted;
        b.light*=causticWindow(m.p)*cloudShadow(m.p);
        // Nothing in shadow, nor behind another body that bends the sun: its own rays come through here.
        causticShadows=true;
        b.light*=shadow(offsetRay(m.p,m.face),-b.d);
        causticShadows=false;
        if(all(lessThanEqual(b.light,vec3(0))))return;
      } else {
        if(!through||(flags&causticRefracts)!=0u)return;
        if(!additiveSurface(m.s))b.light*=sheetTransmission(m.s,color,x.primitive,x.bary,abs(dot(m.face,b.d)),x.t);
        b.o=offsetRay(m.p,-m.face);
        continue;
      }
    }
    const bool bends=(flags&causticRefracts)!=0u,body=(flags&8u)!=0u;
    vec2 rm=vec2(1,0);vec3 plain=color.rgb;
    if(m.s.pbr.z!=0)rm=materialParameters(m.s,m.uv,plain);
    if(inside&&density>0)b.light*=bodyTransmittance(medium,x.t,density);
    // How much of it is reflected here, and how often the ray goes that way.
    float cosine=clamp(-dot(m.n,b.d),0.,1.),reflected=0,chance=0,eta=1;vec3 tint=vec3(1);
    if(through) {
      if(additiveSurface(m.s)){b.o=offsetRay(m.p,-m.face);continue;}
      float ior=causticIndex(m.s),spread=bends?causticSpread(m.s,ior,c.window.z):0;
      if(spread>0) {
        // The setting's colours have a grid each; where a material alone parts them a ray takes one.
        vec3 only;
        if(colour>2u){colour=min(uint(random()*3),2u);b.light*=3;}
        ior=dispersedIndex(ior,spread,colour,band,only);
        b.light*=vec3(equal(uvec3(0u,1u,2u),uvec3(colour)));
      }
      eta=inside?ior:1/ior;
      reflected=causticFresnel(cosine,eta);
      if(!bends)reflected=2*reflected/(1+reflected); // a sheet's both faces
      if(reflected>=1)chance=1;
      else if(mirrors&&!mirrored&&(flags&causticReflects)!=0u)chance=once?1:max(reflected,.5);
      else if((mirrored||!mirrors)&&reflected>.3&&turned)chance=reflected;
    } else {
      float metal=(mirrored||!mirrors?turned:(flags&causticReflects)!=0u)&&m.s.pbr.z!=0?causticMetal(rm):0;
      reflected=metal;chance=metal>0&&mirrors&&!turned?1:metal;
      if(metal>0) {
        vec4 own=materialMetal(m.s);
        vec3 f0=own.w>0?own.rgb:plain;
        tint=f0+(1-f0)*pow(1-cosine,5);
      }
    }
    if(chance>0&&(chance>=1||random()<chance)) {
      const bool total=through&&reflected>=1;
      b.light*=reflected/chance*tint;
      // (Fewer rays of the grid go this way: each stands for more of what lies between.)
      float wider=1/sqrt(chance);b.p*=wider;b.q*=wider;
      vec3 n=m.n;
      if(!total&&m.s.pbr.z!=0) {
        if(through)b.light*=causticSmooth(rm.x);
        if(rm.x>.03) {
          float alpha=rm.x*rm.x;
          mat3 basis=shadingBasis(m.n);
          vec3 wo=transpose(basis)*-b.d,wi=sampleGgx(wo,alpha,vec2(random(),random()));
          if(wo.z<=0||wi.z<=0)return;
          b.light*=ggxG2(wi.z,wo.z,alpha)/ggxG1(wo.z,alpha);
          n=normalize(basis*normalize(wi+wo));
          b.blur+=.5*alpha;
        }
      }
      causticTurn(m,n,0.,b);
      if(dot(b.d,m.face)<=0||all(lessThanEqual(b.light,vec3(0))))return;
      b.o=inside?m.p:offsetRay(m.p,m.face);
      turned=true;mirrored=mirrored||!total;
      continue;
    }
    if(!through) {
      // (What a smooth metal does not reflect it is not lit with either.)
      if(turned&&(mirrored||!mirrors))causticLand(landings,index,m,b,traveled);
      return; // else the sun's own light, or what the body's other rays bring
    }
    if(chance>0){b.light/=1-chance;float wider=1/sqrt(1-chance);b.p*=wider;b.q*=wider;}
    const bool sheet=(m.s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
    // What passes: through a sheet its tint (Fresnel's part in it), into or out of a body what is not reflected.
    if(!bends&&(body||sheet))b.light*=sheetTransmission(m.s,color,x.primitive,x.bary,cosine,x.t);
    else if(sheet)b.light*=sheetTransmission(m.s,color,x.primitive,x.bary,cosine,x.t);
    else b.light*=(1-reflected)*(body?vec3(1):transmissionColor(color.rgb,(flags&32u)!=0u)*(1-color.a));
    if(!bends){b.o=offsetRay(m.p,-m.face);continue;}
    causticTurn(m,m.n,eta,b);
    inside=!inside;turned=true;
    density=inside&&body&&m.s.pbr.w!=0?max(unpackHalf2x16(floatBitsToUint(m.s.pbr.w)).y,0.):0;medium=color.rgb;
    b.o=inside?m.p:offsetRay(m.p,-m.face);
  }
}
#endif
#ifdef CAUSTIC_RECEIVE_PASS
// What the pixel shows, behind the glass in front of it: where it is and which way it faces.
void causticReceive(ivec2 pixel) {
  if(any(greaterThanEqual(pixel,ivec2(frame.target.xy))))return;
  CausticFrame c=CausticFrame(frame.causticMap);
  uint index=uint(pixel.x)+uint(pixel.y)*frame.target.x;
  for(uint i=0u;i<3u;++i)CausticLight(c.light).data[index*3u+i]=0u;
  vec3 origin,direction;
  ray((vec2(pixel)+.5+frame.jitter.xy)/vec2(frame.target.xy)*2-1,frame.inverseCameraRelative,frame.eye.xyz,origin,direction);
  vec3 eye=origin,sight=direction;
  uint layers;
  Hit hit=primarySurface(pixel,origin,direction,true,layers);
  // Off the pixel's line of sight: seen through what bends the view, whether
  // walked past here or replaced by what is behind it (PSR), or in a mirror.
  bool bent=hit.t<1e30&&length(cross(hit.p-eye,sight))>1.5*causticPixelSize(hit.p);
  CausticReceivers(c.receivers).data[index]=
      hit.t<1e30&&!hit.blended?uvec4(floatBitsToUint(hit.p),(packOctahedral(dot(hit.ng,hit.ng)>.5?hit.ng:hit.n)&~1u)|uint(bent)):uvec4(~0u);
}
#endif
#ifdef CAUSTIC_SPLAT_PASS
vec3 causticPixel(vec3 p) { // the pixel that sees p; z: its distance along the view, below 0 behind the camera
  vec4 clip=frame.camera*vec4(p,1);
  return vec3((clip.xy/clip.w*.5+.5)*vec2(frame.target.xy)-.5-frame.jitter.xy,clip.w);
}
// What a pixel shows, from place, along the basis; false where it shows nothing.
bool causticSeen(CausticFrame c,vec2 pixel,vec3 place,mat3 basis,out vec2 off) {
  off=vec2(0);
  ivec2 p=ivec2(round(pixel));
  if(any(lessThan(p,ivec2(0)))||any(greaterThanEqual(p,ivec2(frame.target.xy))))return false;
  uvec4 seen=CausticReceivers(c.receivers).data[uint(p.x)+uint(p.y)*frame.target.x];
  if(seen.x==~0u)return false;
  vec3 d=uintBitsToFloat(seen.xyz)-place;off=vec2(dot(d,basis[0]),dot(d,basis[1]));
  return true;
}
// Glass and water bend the view too: what is behind them does not show where
// the straight line from the eye to it leads. From there on, this follows what
// the pixels do show to the one that shows place. slope: pixels a unit along
// the basis, straight; the view's own from here on.
// Returns how far off it may still be (0: seen straight).
float causticFind(CausticFrame c,vec3 place,mat3 basis,inout vec2 at,inout mat2 slope) {
  ivec2 start=clamp(ivec2(round(at)),ivec2(0),ivec2(frame.target.xy)-1);
  uvec4 first=CausticReceivers(c.receivers).data[uint(start.x)+uint(start.y)*frame.target.x];
  if(first.x==~0u||(first.w&1u)==0u)return 0;
  float straight=abs(determinant(slope));
  vec2 best=at;float nearestYet=1e30;
  for(int i=0;i<8;++i) {
    vec2 off,right,below;
    if(!causticSeen(c,at,place,basis,off))break;
    // (Waves are taken over a few pixels.)
    if(causticSeen(c,at+vec2(3,0),place,basis,right)&&causticSeen(c,at+vec2(0,3),place,basis,below)) {
      mat2 across=mat2((right-off)/3,(below-off)/3);
      float d=determinant(across);
      if(abs(d)*straight>.1&&abs(d)*straight<10)slope=inverse(across);
    }
    vec2 move=-(slope*off);
    float away=length(move);
    if(away<nearestYet){nearestYet=away;best=at;}
    if(away<.5)break;
    at+=move*min(1.,96/away);
  }
  at=best;
  return min(1.+nearestYet,4.);
}
void causticSplat(uint index) {
  CausticFrame c=CausticFrame(frame.causticMap);
  if(index>=c.counts.y)return;
  CausticLanding l=CausticLandings(c.landings).data[index];
  if(all(equal(l.light.rgb,vec3(0))))return;
  vec3 place=uintBitsToFloat(l.place.xyz),at=causticPixel(place);
  vec3 n=unpackOctahedral(l.place.w);
  mat3 basis=shadingBasis(n);
  mat2 m=mat2(l.light.w,l.spread.y,l.spread.y,l.spread.x);
  float determinant=max(m[0][0]*m[1][1]-m[0][1]*m[1][0],1e-30);
  // How far the ellipse reaches over the pixels.
  float h=sqrt(max(m[0][0],m[1][1]));
  {
    // For mirrors: places spread over it, about two for each square it covers.
    rng=hash(index^hash(frame.config.z^0x6d697272u));
    float along=sqrt(m[0][0]),skew=m[0][1]/max(along,1e-20),turn=6.28318530718*random(),square;
    causticCell(place,n,square);
    uint places=uint(clamp(2*3.14159265*sqrt(determinant)/square,1.,24.));
    CausticCells cells=CausticCells(c.cells);
    for(uint k=0u;k<places;++k) {
      float r=sqrt((float(k)+random())/float(places)),angle=turn+float(k)*2.39996323;
      vec2 q=r*vec2(cos(angle),sin(angle));
      vec3 p=place+basis[0]*(along*q.x)+basis[1]*(skew*q.x+sqrt(max(m[1][1]-skew*skew,0.))*q.y);
      float area;uint key=causticCell(p,n,area),slot=key&(causticCellCount-1u);
      for(uint i=0u;i<4u;++i,slot=(slot+1u)&(causticCellCount-1u)) {
        uint held=atomicCompSwap(cells.data[slot].x,0u,key);
        if(held!=0u&&held!=key)continue;
        uvec3 add=uvec3(min(l.light.rgb/(area*float(places))*causticLightUnit,vec3(1e8))+random());
        atomicAdd(cells.data[slot].y,add.r);atomicAdd(cells.data[slot].z,add.g);atomicAdd(cells.data[slot].w,add.b);
        break;
      }
    }
  }
  if(at.z<=1e-4)return;
  vec3 a=causticPixel(place+basis[0]*h*.25),b=causticPixel(place+basis[1]*h*.25);
  if(a.z<=1e-4||b.z<=1e-4)return;
  mat2 slope=mat2(a.xy-at.xy,b.xy-at.xy)/(h*.25);
  float about=causticFind(c,place,basis,at.xy,slope);
  mat2 screen=slope*m*transpose(slope);
  vec2 reach=min(sqrt(max(vec2(screen[0][0],screen[1][1]),vec2(0)))+about,vec2(96));
  ivec2 from=max(ivec2(ceil(at.xy-reach)),ivec2(0)),to=min(ivec2(floor(at.xy+reach)),ivec2(frame.target.xy)-1);
  if(any(lessThan(to,from)))return; // between the pixels' centres
  ivec2 size=to-from+1;
  uint count=uint(size.x*size.y);
  float thick=.15*h+2*causticPixelSize(place);
  vec3 most=l.light.rgb*(2/3.14159265/sqrt(determinant))*causticLightUnit;
  mat2 across=mat2(m[1][1],-m[0][1],-m[1][0],m[0][0])/determinant;
  // Every pixel under it; under a wide one places spread over it (a spiral),
  // each for its share of the pixels there are.
  const bool wide=count>c.counts.w;
  float covered=3.14159265*sqrt(determinant)*abs(slope[0][0]*slope[1][1]-slope[0][1]*slope[1][0]);
  uint visits=wide?uint(clamp(1.5*covered,8.,float(c.counts.w))):count;
  float lengthwise=sqrt(m[0][0]),skew=m[0][1]/max(lengthwise,1e-20),turn=0;
  mat2 root=mat2(lengthwise,skew,0,sqrt(max(m[1][1]-skew*skew,0.)));
  rng=hash(index^hash(frame.config.z^0x73706c61u));
  if(wide){turn=6.28318530718*random();most*=covered/float(visits);}
  for(uint i=0u;i<visits;++i) {
    ivec2 pixel=from+ivec2(i%uint(size.x),i/uint(size.x));
    if(wide) {
      float r=sqrt((float(i)+random())/float(visits)),angle=turn+float(i)*2.39996323;
      pixel=ivec2(round(at.xy+slope*(root*(r*vec2(cos(angle),sin(angle))))));
      if(any(lessThan(pixel,ivec2(0)))||any(greaterThanEqual(pixel,ivec2(frame.target.xy))))continue;
    }
    uint to3=uint(pixel.x)+uint(pixel.y)*frame.target.x;
    uvec4 seen=CausticReceivers(c.receivers).data[to3];
    if(seen.x==~0u)continue;
    vec3 off=uintBitsToFloat(seen.xyz)-place;
    if(abs(dot(off,n))>thick||dot(unpackOctahedral(seen.w),n)<.6)continue;
    vec2 q=vec2(dot(off,basis[0]),dot(off,basis[1]));
    float within=1-dot(q,across*q);
    if(within<=0)continue;
    uvec3 add=uvec3(min(most*within,vec3(1e8))+random());
    if(add.r!=0u)atomicAdd(CausticLight(c.light).data[to3*3u],add.r);
    if(add.g!=0u)atomicAdd(CausticLight(c.light).data[to3*3u+1u],add.g);
    if(add.b!=0u)atomicAdd(CausticLight(c.light).data[to3*3u+2u],add.b);
  }
}
#endif
