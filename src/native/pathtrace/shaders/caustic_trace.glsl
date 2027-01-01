// The passes of the light glass, water and metal throw (caustics.glsl):
// causticTrace sends the sun's rays through the casters and notes where they
// land, causticReceive what each pixel shows, causticSplat lights the pixels.
//
// A landing: position, normal (octahedral); the light in it (the sun's
// irradiance times the area), and its spread on the surface: the matrix M of
// the ellipse q' M^-1 q = 1 it covers, along the normal's basis (shadingBasis).
struct CausticLanding { uvec4 place; vec4 light; vec4 spread; }; // light.w, spread: M's xx, yy, xy
layout(buffer_reference,std430,buffer_reference_align=16) buffer CausticLandings { CausticLanding data[]; };
// The spectrum in three parts, and the whole (3), by how far the index is off
// the d line's in spreads (dispersionBands): each ray stands for one.
const float causticParts[4]=float[4](-.388,0.,.55,1.745);
vec2 causticPart(uint part) { return part>2u?vec2(causticParts[0],causticParts[3]):vec2(causticParts[part],causticParts[part+1u]); }
#ifdef CAUSTIC_TRACE_PASS
const float causticReach=1e5;
// A ray with the two beside it in its grid (ray differentials, Igehy 1999): how
// its point and its direction change from one to the next, each way. What lies
// between them when it lands is what the ray lights, so rays side by side cover
// a surface without gaps however far the light spreads, and sharply where it
// is focused. The third is the same for its colour's band of wavelengths (half
// of it), and blur an angle all around, the sun's size and what gloss adds:
// spread that way, not by chance from ray to ray, they leave no noise.
struct CausticBeam { vec3 o,d; mat3 p,q; vec3 light; float blur; };
vec3 causticBend(vec3 d,vec3 n,float eta) { return eta==0?reflect(d,n):refract(d,n,eta); }
// The surface where the beam meets it: its shading normal toward the ray and how
// that changes between the rays, the face's, the map coordinates.
// twist: how far the normals at the corners are off an even change, which is all a patch can follow.
struct CausticSurface { vec3 p,n,face; mat3 bend; vec2 uv; float twist; };
CausticSurface causticMeet(Surface s,Intersection x,inout CausticBeam b) {
  CausticSurface m;
  uint tri=x.primitive*3;
  Vertex va=s.vertices.v[s.indices.i[tri]],vb=s.vertices.v[s.indices.i[tri+1]],vc=s.vertices.v[s.indices.i[tri+2]];
  vec3 e1=x.model*vec4(vb.position.xyz-va.position.xyz,0),e2=x.model*vec4(vc.position.xyz-va.position.xyz,0),wide=cross(e1,e2);
  float area2=max(dot(wide,wide),1e-30);
  m.face=wide/sqrt(area2);
  if(dot(m.face,b.d)>0)m.face=-m.face;
  m.p=b.o+b.d*x.t;
  // The rays beside it go on to the same plane.
  float into=min(dot(b.d,m.face),-1e-3);
  for(int i=0;i<3;++i) {
    vec3 q=b.p[i]+x.t*b.q[i];
    b.p[i]=q-b.d*(dot(q,m.face)/into);
  }
  mat3 toWorld=transpose(inverse(mat3(x.model)));
  vec3 na=toWorld*vertexNormal(va),nb=toWorld*vertexNormal(vb),nc=toWorld*vertexNormal(vc);
  vec2 ub=vb.uv.xy-va.uv.xy,uc=vc.uv.xy-va.uv.xy;
  m.uv=va.uv.xy+x.bary.x*ub+x.bary.y*uc;
  mat3x2 along; // barycentrics from one ray to the next
  for(int i=0;i<3;++i)along[i]=vec2(dot(cross(b.p[i],e2),wide),dot(cross(e1,b.p[i]),wide))/area2;
  bool mapped=s.pbrTextures.z!=0;
  if(mapped){uvGradX=ub*along[0].x+uc*along[0].y;uvGradY=ub*along[1].x+uc*along[1].y;}
  // Smooth normals between the corners, bumps by the map: at the four corners of
  // the ray's cell, which it shares with the rays beside it. So their patches
  // join wherever the bumps are finer than the rays, rather than each stand
  // alone and twinkle. (A lesser cell where that is far.)
  vec3 normals[5];vec2 steps[3];
  for(int i=0;i<3;++i)steps[i]=along[i]*min(1.,.5/max(max(abs(along[i].x),abs(along[i].y)),1e-6));
  const bool banded=dot(b.p[2],b.p[2])>0;
  // The water's own waves (water_waves.glsl) tilt it too, and their foam shades what lies below.
  WaterField field;
  const bool waves=frame.waterField!=0ul&&waterAt(s,m.p,field);
  float foam=0;
  for(int i=0;i<(banded?5:4);++i) {
    vec2 at=x.bary+(i==4?steps[2]:(float(i&1)-.5)*steps[0]+(float(i>>1)-.5)*steps[1]);
    vec3 n=na*(1-at.x-at.y)+nb*at.x+nc*at.y;
    n=dot(n,n)>1e-12?normalize(n):m.face;
    if(dot(n,m.face)<0)n=-n;
    if(mapped)n=materialNormal(s,va.uv.xy+at.x*ub+at.y*uc,materialBasis(n,e1,e2,ub,uc),-b.d);
    if(waves) {
      vec2 off=at-x.bary;
      vec4 wave=waterSample(field,waterPlaneAxes(m.p+off.x*e1+off.y*e2,field.config.y),0u);
      n=waterTilted(field,n,wave.xy);
      if(i<4)foam+=.25*wave.w;
    }
    normals[i]=n;
  }
  if(foam>0)b.light*=1-.7*min(foam*field.uvAxes[0].w,1.);
  uvGradX=uvGradY=vec2(0);
  vec3 middle=normals[0]+normals[1]+normals[2]+normals[3];
  middle=dot(middle,middle)>1e-12?normalize(middle):m.face;
  vec3 scale;
  for(int i=0;i<3;++i)scale[i]=1/clamp(.5/max(max(abs(along[i].x),abs(along[i].y)),1e-6),1e-6,1.);
  m.bend[0]=.5*scale.x*(normals[1]+normals[3]-normals[0]-normals[2]);
  m.bend[1]=.5*scale.y*(normals[2]+normals[3]-normals[0]-normals[1]);
  m.bend[2]=banded?scale.z*(normals[4]-middle):vec3(0);
  m.twist=.25*max(scale.x,scale.y)*length(normals[0]-normals[1]-normals[2]+normals[3]);
  normals[0]=middle;
  // (Seen from behind, as at the rim of a coarse ball, it takes the nearest it may.)
  m.n=dot(normals[0],b.d)<-1e-3?normals[0]:normalize(normals[0]-(dot(normals[0],b.d)+2e-3)*b.d);
  return m;
}
// Turns the beam at the surface. eta: 0 where it is reflected; low, high: at the ends of its colour's band.
void causticTurn(CausticSurface m,vec3 n,float eta,float low,float high,inout CausticBeam b) {
  vec3 d=normalize(causticBend(b.d,n,eta));
  // What the patch cannot follow widens it: it is sharp only where the bumps are wider than the rays.
  b.blur+=min(2*(eta==0?2:abs(1-eta))*m.twist,.3);
  for(int i=0;i<3;++i) {
    float h=min(1.,.1/max(max(length(b.q[i]),length(m.bend[i])),1e-9));
    vec3 beside=causticBend(normalize(b.d+h*b.q[i]),normalize(n+h*m.bend[i]),eta);
    b.q[i]=dot(beside,beside)>0?(normalize(beside)-d)/h:vec3(0);
  }
  if(low!=high) {
    vec3 one=causticBend(b.d,n,low),other=causticBend(b.d,n,high);
    if(dot(one,one)>0&&dot(other,other)>0)b.q[2]+=.5*(normalize(other)-normalize(one));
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
          acceptCandidate(s,rayQueryGetIntersectionPrimitiveIndexEXT(query,false),rayQueryGetIntersectionBarycentricsEXT(query,false),origin,direction,false)))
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
void causticLand(CausticLandings landings,uint index,CausticSurface m,CausticBeam b,float traveled,bool later,uint part) {
  mat3 basis=shadingBasis(m.face);
  // The ellipse the grid's cells there overlap by half with, never less than a
  // pixel, and as wide as a rough surface on the way makes it.
  float pixel=causticPixelSize(m.p),least=.5*pixel+traveled;
  vec3 spread=vec3(least*least,least*least,0);
  // (A patch is no wider than a metre and a half, or than what is but a small
  // part of the view. The light past it is left out: drawn together it would
  // show as a spot.)
  float widest=max(max(64*pixel,1.5*CausticFrame(frame.causticMap).window.x),2*least);
  for(int i=0;i<2;++i) {
    vec2 a=1.4*vec2(dot(b.p[i],basis[0]),dot(b.p[i],basis[1]));
    float held=min(1.,widest/max(length(a),1e-20));
    a*=held;b.light*=held;
    spread+=vec3(a*a,a.x*a.y);
  }
  // What is reflected inside a body has few rays: a long thin patch of one shows
  // as a streak of a single colour.
  if(later)spread.xy+=.12*(spread.x+spread.y);
  CausticLanding l;
  l.place=uvec4(floatBitsToUint(m.p),(packOctahedral(m.face)&~3u)|part);
  l.light=vec4(b.light,spread.x);
  // From its middle to where its last colour lands (causticSplat).
  vec2 apart=vec2(dot(b.p[2],basis[0]),dot(b.p[2],basis[1]));
  apart*=min(1.,widest/max(length(apart),1e-20));
  l.spread=vec4(spread.y,spread.z,apart);
  landings.data[index]=l;
}
// How far the light that passes p lands out of view, 0 to 1 (caustics_policy.h causticHidden).
float causticHidden(CausticFrame c,vec3 p,bool mirrored) {
  float least=1e30,at=mirrored?0:16;
  for(float reach=8;reach>.1;reach*=.5) {
    vec4 q=vec4(p+at*c.window.x*frame.lightDirection.xyz,1);
    float outside=-1e30,slope=0;
    for(int i=0;i<5;++i) {
      float far=-dot(c.planes[i],q);
      if(far>outside){outside=far;slope=-dot(c.planes[i].xyz,frame.lightDirection.xyz);}
    }
    least=min(least,outside-(mirrored?7.:1.5+.3*at)*c.window.x);
    if(mirrored)break;
    at+=slope>.3?-reach:reach;
  }
  return clamp(least/(3*c.window.x),0.,1.);
}
// log2 of the rays' spacing due where they meet a body at p (5: causticNear).
float causticSpacing(CausticFrame c,vec3 p,float detail,float radius,bool mirrored) {
  // (A body of moderate size has the same rays wherever the camera is: causticWide.)
  float wide=clamp((radius/c.window.x-8)/5,0.,1.);
  float away=length(vec2(distance(p,frame.eye.xyz),5*c.window.x));
  away=mix(10*c.window.x,away,wide);
  return max(log2(detail*away)+(wide>0?2.5*wide*causticHidden(c,p,mirrored):0),log2(.0015*c.window.x));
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
  if(own>=source.rays.y*source.rays.y)return;
  // (The same for each colour's ray through a place: what chance decides is not coloured.)
  // Nor does it change from frame to frame: the light holds still where all does.
  rng=hash(own^hash(source.range.z));
  uvec2 cell=uvec2(own%source.rays.y,own/source.rays.y);
  const bool ofLamp=(source.rays.w&32u)!=0u;
  vec2 stretch=(ofLamp?source.area.zz:source.area.zw)/float(source.rays.y);
  vec2 q=(ofLamp?vec2(0):vec2(c.u.w,c.v.w))+source.area.xy+(vec2(cell)+.5)*stretch;
  // Which way a ray goes where it could go two is spread evenly over those beside it, not by chance.
  float choice=fract(dot(vec2(cell),vec2(.7548776662,.5698402910))+.5);
  vec3 sun=frame.lightDirection.xyz;
  float radius=source.center.w;
  CausticBeam b;
  CausticLamp lamp;LightEmitter light;
  float limit=2.05*radius,total=0; // how far the body is at most; the way from the lamp
  if(ofLamp) {
    // From its middle, over a face of the cube about it: its size blurs them past the body (below).
    if(any(greaterThan(abs(q),vec2(1))))return;
    lamp=CausticLamps(c.lamps).data[(source.rays.w>>8)&0xffffu];
    light=LightEmitters(frame.lightEmitters).data[lamp.source.x];
    uint face=source.rays.w>>24,axis=face>>1;
    vec3 d=vec3(0),u=vec3(0),v=vec3(0);
    d[axis]=(face&1u)!=0u?-1:1;u[(axis+1u)%3u]=1;v[(axis+2u)%3u]=1;
    d+=q.x*u+q.y*v;
    float far=length(d),start=uintBitsToFloat(lamp.source.y);
    b.d=d/far;
    b.q=mat3((u-b.d*dot(u,b.d))*(stretch.x/far),(v-b.d*dot(v,b.d))*(stretch.y/far),vec3(0));
    b.o=lamp.place.xyz+b.d*start;b.p=start*b.q;total=start;
    b.light=lamp.strength.rgb*emitterShaping(light,b.d)*emitterCookie(light,b.d)*(source.area.w*stretch.x*stretch.y/(far*far*far));
    if(all(lessThanEqual(b.light,vec3(0))))return;
    b.blur=0;
    shadowWithoutPlayer=carriedLight(light);
    limit=max(distance(lamp.place.xyz,source.center.xyz)+radius-start,0.);
  } else {
  b.d=sun;
  b.o=q.x*c.u.xyz+q.y*c.v.xyz+sun*(dot(source.center.xyz,sun)-1.01*radius);
  b.p=mat3(c.u.xyz*stretch.x,c.v.xyz*stretch.y,vec3(0));b.q=mat3(0);
  b.light=stretch.x*stretch.y*c.unit.y*frame.lightRadiance.rgb;b.blur=1.2*frame.sun.x;
  }
  traceMask=shadowMask()|blendedInstanceMask;
  uvGradX=uvGradY=vec2(0);
  // The rays a body reflects are grids of their own (mirrors): where they first meet it, or later on.
  const bool mirrors=(source.rays.w&4u)!=0u,first=(source.rays.w&8u)!=0u;
  bool started=false,inside=false,turned=false,mirrored=false,begun=false; // begun: past where it first met the body
  uint colour=source.rays.w&3u;
  vec3 medium=vec3(1);float density=0,around=1; // around: the index of what the ray is in
  float traveled=0; // the blur's spread so far
  for(uint step=0u;step<20u;++step) {
    Intersection x;
    if(inside)x=causticInside(b.o,b.d,min(1e-3*radius,1e-3*c.window.x));
    else x=nearest(b.o,b.d,started?causticReach:limit,0.);
    if(x.surface==~0u) {
      if(!inside)return;
      inside=false;around=1;continue; // out through a gap in the mesh
    }
    Surface s=surfaces[x.surface];
    s.indices=s.traceIndices;
    CausticSurface m=causticMeet(s,x,b);
    total+=x.t;
    if(started)traveled+=b.blur*x.t;
    else limit-=x.t;
    uint flags=s.state.w;
    vec4 color=albedo(s,x.primitive,x.bary);
    const bool through=blendedAtAlpha(s,color.a);
    if(!started) {
      // What the sun meets first within the body's bounds is the body, or something in front of it.
      const bool own=ofLamp&&causticLampOwn(lamp,m.p);
      if(!own&&x.surface-source.range.x<source.range.y&&(flags&(causticRefracts|causticReflects))!=0u) {
        started=true;
        if(ofLamp) {
          // (Nothing was in its way: the ray came from the lamp itself.)
          b.light*=causticLampReach(lamp,m.p);
          b.blur=1.2*lamp.place.w/max(total,lamp.place.w);
        } else {
        // Of the two spacings around the one due here each has its share: no
        // step shows where one gives way to the next.
        float share=1-abs(causticSpacing(c,m.p,uintBitsToFloat(source.range.w),radius,mirrors)-uintBitsToFloat(source.rays.z));
        if(share<=0)return;
        b.light*=share*causticWindow(m.p)*cloudShadow(m.p)*flowShadow(m.p,-b.d);
        // Nothing in shadow, nor behind another body that bends the sun: its own rays come through here.
        causticShadows=true;
        b.light*=shadow(offsetRay(m.p,m.face),-b.d);
        causticShadows=false;
        }
        if(all(lessThanEqual(b.light,vec3(0))))return;
      } else {
        if(!through||(!own&&(flags&causticRefracts)!=0u))return;
        if(!additiveSurface(s))b.light*=sheetTransmission(s,color,x.primitive,x.bary,abs(dot(m.face,b.d)),x.t);
        b.o=offsetRay(m.p,-m.face);
        continue;
      }
    }
    const bool bends=(flags&causticRefracts)!=0u,body=(flags&8u)!=0u;
    vec2 rm=vec2(1,0);vec3 plain=color.rgb;
    if(s.pbr.z!=0)rm=materialParameters(s,m.uv,plain);
    if(inside&&density>0)b.light*=bodyTransmittance(medium,x.t,density);
    // How much of it is reflected here, and how often the ray goes that way.
    float cosine=clamp(-dot(m.n,b.d),0.,1.),reflected=0,chance=0,eta=1,etaLow=1,etaHigh=1,ownIndex=1;vec3 tint=vec3(1);
    if(through) {
      if(additiveSurface(s)){b.o=offsetRay(m.p,-m.face);continue;}
      float ior=causticIndex(s),spread=bends?causticSpread(s,ior,c.window.z):0;
      if(spread>0) {
        vec2 part=max(ior+spread*causticPart(colour),1.0001);
        float low=part.x,high=part.y;
        ior=.5*(low+high);
        etaLow=inside?low:1/low;etaHigh=inside?high:1/high;
      }
      // (A sheet has the same on both its sides, whatever that is: an aquarium's
      // pane passes light from the water, which the water's own surface would hold in.)
      eta=bends?(inside?ior:1/ior):min(around/ior,ior/around);
      if(bends)ownIndex=ior;
      reflected=causticFresnel(cosine,eta);
      if(!bends)reflected=2*reflected/(1+reflected); // a sheet's both faces
      if(reflected>=1)chance=1;
      else if(mirrors&&!mirrored&&(flags&causticReflects)!=0u)chance=first?1:!begun?0:max(reflected,.6);
      else if((mirrored||!mirrors)&&reflected>.3&&turned)chance=reflected;
    } else {
      float metal=(mirrored||!mirrors?turned:(flags&causticReflects)!=0u)&&s.pbr.z!=0?causticMetal(rm):0;
      reflected=metal;chance=metal>0&&mirrors&&!turned?1:metal;
      if(metal>0) {
        vec4 own=materialMetal(s);
        vec3 f0=own.w>0?own.rgb:plain;
        tint=f0+(1-f0)*pow(1-cosine,5);
      }
    }
    choice=fract(choice+.6180339887);
    begun=true;
    if(chance>0&&(chance>=1||choice<chance)) {
      const bool total=through&&reflected>=1;
      b.light*=reflected/chance*tint;
      // (Fewer rays of the grid go this way: each stands for more of what lies between.)
      float wider=1/sqrt(chance);b.p*=wider;b.q*=wider;
      vec3 n=m.n;
      if(!total&&s.pbr.z!=0) {
        if(through)b.light*=causticSmooth(rm.x);
        const float alpha=rm.x*rm.x;
        if(rm.x>.03&&alpha<=.125)b.blur+=2.5*alpha;
        else if(rm.x>.03) {
          mat3 basis=shadingBasis(m.n);
          vec3 wo=transpose(basis)*-b.d,wi=sampleGgx(wo,alpha,vec2(random(),random()));
          if(wo.z<=0||wi.z<=0)return;
          b.light*=ggxG2(wi.z,wo.z,alpha)/ggxG1(wo.z,alpha);
          n=normalize(basis*normalize(wi+wo));
          b.blur+=alpha;
        }
      }
      causticTurn(m,n,0.,1.,1.,b);
      if(dot(b.d,m.face)<=0||all(lessThanEqual(b.light,vec3(0))))return;
      b.o=inside?m.p:offsetRay(m.p,m.face);
      if(mirrors&&!first&&!mirrored&&!total)b.blur+=.05;
      turned=true;mirrored=mirrored||!total;
      continue;
    }
    if(!through) {
      // (What a smooth metal does not reflect it is not lit with either.)
      if(ofLamp)b.light*=emitterFalloff(light,total*total);
      if(turned&&(mirrored||!mirrors))causticLand(landings,index,m,b,traveled,mirrors&&!first,colour);
      return; // else the sun's own light, or what the body's other rays bring
    }
    if(chance>0){b.light/=1-chance;float wider=1/sqrt(1-chance);b.p*=wider;b.q*=wider;}
    const bool sheet=(s.material.x&measuredSheetMaterialFlag)!=0u&&frame.sheetMaterials!=0;
    // What passes: through a sheet its tint (Fresnel's part in it), into or out of a body what is not reflected.
    if(!bends&&(body||sheet))b.light*=sheetTransmission(s,color,x.primitive,x.bary,cosine,x.t);
    else if(sheet)b.light*=sheetTransmission(s,color,x.primitive,x.bary,cosine,x.t);
    else b.light*=(1-reflected)*(body?vec3(1):transmissionColor(color.rgb,(flags&32u)!=0u)*(1-color.a));
    if(!bends){b.o=offsetRay(m.p,-m.face);continue;}
    causticTurn(m,m.n,eta,etaLow,etaHigh,b);
    inside=!inside;turned=true;
    around=inside?ownIndex:1;
    density=inside&&body&&s.pbr.w!=0?max(unpackHalf2x16(floatBitsToUint(s.pbr.w)).y,0.):0;medium=color.rgb;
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
  for(uint level=0u;level<causticLevels;++level) {
    uint side=causticLevelSide(level);
    if(all(equal(uvec2(pixel)%side,uvec2(0))))
      for(uint i=0u;i<3u;++i)CausticLight(c.light).data[causticTexel(level,uvec2(pixel)/side)*3u+i]=0u;
  }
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
  if(bent&&!hit.blended)CausticCells(c.cells).data[causticCellCount].x=1u;
}
#endif
#ifdef CAUSTIC_SPLAT_PASS
vec3 causticPixel(vec3 p) { // the pixel that sees p; z: its distance along the view, below 0 behind the camera
  vec4 clip=frame.camera*vec4(p,1);
  return vec3((clip.xy/clip.w*.5+.5)*vec2(frame.target.xy)-.5-frame.jitter.xy,clip.w);
}
// Light in whole steps, each eight of the finest: faint light is added to few
// pixels, by chance as much as it is, as each addition costs the same.
uvec3 causticSteps(vec3 light) { return uvec3(min(light*.125,vec3(1e8))+random())*8u; }
// One patch of light: an ellipse (m: its radii's squares) about a place.
void causticPatch(CausticFrame c,vec3 place,vec3 n,mat3 basis,mat2 m,vec3 carried,uint seed) {
  vec3 at=causticPixel(place);
  float determinant1=max(m[0][0]*m[1][1]-m[0][1]*m[1][0],1e-30);
  // How far the ellipse reaches over the pixels.
  float h=sqrt(max(m[0][0],m[1][1]));
  CausticCells cells=CausticCells(c.cells);
  if(cells.data[causticCellCount].x!=0u) {
    CausticGrid g=causticGrid(n);
    float wide=sqrt(max(m[0][0],m[1][1]));
    int finest=causticFinest(place),level=clamp(int(ceil(log2(max(wide*.5,1e-6)))),finest,finest+4);
    float side=exp2(float(level));
    // (No smaller than a square: between their middles it would be lost, and on one far too bright.)
    mat2 spread=m+mat2(.6*side*side);
    float area=max(determinant(spread),1e-30);
    // Its reach along the squares' axes: the ellipse's, on the surface.
    vec3 across0=basis[0],across1=basis[1];
    vec2 u=vec2(across0[g.order.x],across1[g.order.x]),v=vec2(across0[g.order.y],across1[g.order.y]);
    vec2 span=min(sqrt(max(vec2(dot(u,spread*u),dot(v,spread*v)),vec2(0)))/side,vec2(4)),middle=vec2(place[g.order.x],place[g.order.y])/side-.5;
    ivec2 low=ivec2(ceil(middle-span)),high=ivec2(floor(middle+span));
    mat2 inner=mat2(spread[1][1],-spread[0][1],-spread[1][0],spread[0][0])/area;
    vec3 light=carried*(2/3.14159265/sqrt(area))*causticLightUnit;
    rng=hash(seed^hash(frame.config.z^0x6d697272u));
    if(low.x<=high.x&&low.y<=high.y)atomicOr(cells.data[causticCellCount].y,1u<<(uint(level+64)&31u));
    for(int y=low.y;y<=high.y;++y)for(int x=low.x;x<=high.x;++x) {
      vec3 p=causticMiddle(g,place,ivec2(x,y),side),off=p-place;
      vec2 q=vec2(dot(off,basis[0]),dot(off,basis[1]));
      float within=1-dot(q,inner*q);
      if(within<=0)continue;
      uvec2 keyed=causticKey(g,p,ivec2(x,y),level);uint key=keyed.x,slot=keyed.y;
      for(uint i=0u;i<6u;++i,slot=(slot+1u)&(causticCellCount-1u)) {
        uint held=atomicCompSwap(cells.data[slot].x,0u,key);
        if(held!=0u&&held!=key)continue;
        uvec3 add=causticSteps(light*within);
        atomicAdd(cells.data[slot].y,add.r);atomicAdd(cells.data[slot].z,add.g);atomicAdd(cells.data[slot].w,add.b);
        break;
      }
    }
  }
  if(at.z<=1e-4)return;
  vec3 a=causticPixel(place+basis[0]*h*.25),b=causticPixel(place+basis[1]*h*.25);
  if(a.z<=1e-4||b.z<=1e-4)return;
  mat2 slope=mat2(a.xy-at.xy,b.xy-at.xy)/(h*.25);
  float turns=slope[0][0]*slope[1][1]-slope[0][1]*slope[1][0];
  if(!(abs(turns)>1e-20))return; // edge on
  // Every picture it goes into sees it as through a texel: widened by one, or a
  // thin one falls between their middles and flickers as the camera moves. The
  // first in which it covers few enough texels takes it.
  mat2 back=inverse(slope),texelSpread=1.44*back*transpose(back),seenAs=m;
  uint level=0u;float side=1,determinant2=0;
  for(;;++level) {
    side=float(causticLevelSide(level));
    seenAs=m+side*side*texelSpread;
    determinant2=max(determinant(seenAs),1e-30);
    if(3.14159265*sqrt(determinant2)*abs(turns)<=.8*float(c.counts.w)*side*side||level==causticLevels-1u)break;
  }
  slope/=side;at.xy=(at.xy+.5)/side-.5;
  mat2 screen=slope*seenAs*transpose(slope);
  ivec2 whole=ivec2(causticLevelSize(level));
  float tall=sqrt(max(screen[1][1],0.));
  if(!(tall<8192))return;
  int low=max(int(ceil(at.y-tall)),0),high=min(int(floor(at.y+tall)),whole.y-1);
  if(high<low)return;
  if(level>0u)atomicOr(CausticCells(c.cells).data[causticCellCount].z,1u<<level);
  float thick=.15*sqrt(max(seenAs[0][0],seenAs[1][1]))+2*causticPixelSize(place);
  vec3 most=carried*(2/3.14159265/sqrt(determinant2))*causticLightUnit;
  mat2 across=mat2(seenAs[1][1],-seenAs[0][1],-seenAs[1][0],seenAs[0][0])/determinant2;
  float lean=screen[0][1]/max(screen[1][1],1e-20),broad=sqrt(max(screen[0][0]-lean*screen[0][1],0.));
  rng=hash(seed^hash(frame.config.z^0x73706c61u));
  uint left=2u*c.counts.w;
  for(int y=low;y<=high;++y) {
    // The ellipse's own part of the row.
    float up=(float(y)-at.y)/tall,half1=broad*sqrt(max(1-up*up,0.)),mid=at.x+lean*(float(y)-at.y);
    int from=max(int(ceil(mid-half1)),0),to=min(int(floor(mid+half1)),whole.x-1);
    for(int x=from;x<=to;++x) {
      if(left--==0u)return;
      uvec2 texel=uvec2(x,y);
      uvec4 seen=causticReceiver(c,level,texel);
      if(seen.x==~0u||(seen.w&1u)!=0u)continue;
      vec3 off=uintBitsToFloat(seen.xyz)-place;
      if(abs(dot(off,n))>thick||dot(unpackOctahedral(seen.w),n)<.6)continue;
      vec2 q=vec2(dot(off,basis[0]),dot(off,basis[1]));
      float within=1-dot(q,across*q);
      if(within<=0)continue;
      uvec3 add=causticSteps(most*within);
      if(all(equal(add,uvec3(0))))continue;
      uint to3=causticTexel(level,texel)*3u;
      if(add.r!=0u)atomicAdd(CausticLight(c.light).data[to3],add.r);
      if(add.g!=0u)atomicAdd(CausticLight(c.light).data[to3+1u],add.g);
      if(add.b!=0u)atomicAdd(CausticLight(c.light).data[to3+2u],add.b);
    }
  }
}
// How much of red's, green's and blue's response lies below an index so far off
// the d line's (dispersionBands, each colour's falling by eighths).
vec3 causticBelow(float x) {
  vec3 below=vec3(0);
  for(uint colour=0u;colour<3u;++colour)for(uint i=0u;i<8u;++i) {
    float high=dispersionBands[colour*9u+i],low=dispersionBands[colour*9u+i+1u];
    if(colour+i==0u){high=1.745;low=.95;} // (red's violet end: none of it between)
    below[colour]+=.125*clamp((x-low)/(high-low),0.,1.);
  }
  return below;
}
// What a landing lights. Where its part of the spectrum lands farther apart
// than the patch is wide, slices of it, each where and in the colour it is:
// together a continuous spectrum, and white where they fall on one another.
void causticSplat(uint index) {
  CausticFrame c=CausticFrame(frame.causticMap);
  if(index>=c.counts.y)return;
  CausticLanding l=CausticLandings(c.landings).data[index];
  if(all(equal(l.light.rgb,vec3(0))))return;
  vec3 place=uintBitsToFloat(l.place.xyz),n=unpackOctahedral(l.place.w&~3u);
  mat3 basis=shadingBasis(n);
  mat2 m=mat2(l.light.w,l.spread.y,l.spread.y,l.spread.x);
  uint part=l.place.w&3u;
  vec2 apart=l.spread.zw,ends=causticPart(part);
  float reach=length(apart);
  uint slices=1u;
  if(reach>0) {
    vec2 toward=apart/reach;
    float across=inversesqrt(max(dot(toward,inverse(m)*toward),1e-30));
    slices=uint(clamp(ceil(2*reach/(1.1*max(across,1.5*causticPixelSize(place)))),1.,part>2u?14.:7.));
    m+=outerProduct(toward,toward)*(2*reach*reach/float(slices*slices));
  }
  if(slices==1u&&part>2u){causticPatch(c,place,n,basis,m,l.light.rgb,index);return;}
  vec3 below=vec3(0);
  for(uint i=0u;i<slices;++i) {
    float last=float(i+1u)/float(slices);
    vec3 next=i==0u?causticBelow(ends.x):below;
    below=causticBelow(mix(ends.x,ends.y,last));
    vec3 light=l.light.rgb*(below-next);
    vec2 off=apart*((2*float(i)+1)/float(slices)-1);
    if(any(greaterThan(light,vec3(0))))causticPatch(c,place+basis[0]*off.x+basis[1]*off.y,n,basis,m,light,index*16u+i);
  }
}
#endif
#ifdef CAUSTIC_MERGE_PASS
// The pixel's light: with the smaller pictures', from the texels around it that
// show the same surface; in a mirror or through water, the squares'.
void causticMerge(ivec2 pixel) {
  if(any(greaterThanEqual(pixel,ivec2(frame.target.xy))))return;
  CausticFrame c=CausticFrame(frame.causticMap);
  CausticLight light=CausticLight(c.light);
  uvec4 here=causticReceiver(c,0u,uvec2(pixel));
  if(here.x==~0u)return;
  vec3 p=uintBitsToFloat(here.xyz),n=unpackOctahedral(here.w),sum=vec3(0);
  if((here.w&1u)!=0u) {
    // Not on the line of sight: by place, between the four squares around it, of each size.
    CausticCells cells=CausticCells(c.cells);
    CausticGrid g=causticGrid(n);
    uint used=cells.data[causticCellCount].y;
    int finest=causticFinest(p);
    for(int level=finest-1;level<=finest+5;++level) {
      if((used&(1u<<(uint(level+64)&31u)))==0u)continue;
      float side=exp2(float(level));
      vec2 at=vec2(p[g.order.x],p[g.order.y])/side-.5,base=floor(at),part=at-base;
      for(int k=0;k<4;++k) {
        ivec2 cell=ivec2(base)+ivec2(k&1,k>>1);
        uvec2 keyed=causticKey(g,causticMiddle(g,p,cell,side),cell,level);uint key=keyed.x,slot=keyed.y;
        for(uint i=0u;i<6u;++i,slot=(slot+1u)&(causticCellCount-1u)) {
          uvec4 held=cells.data[slot];
          if(held.x==0u)break;
          if(held.x!=key)continue;
          sum+=((k&1)!=0?part.x:1-part.x)*((k>>1)!=0?part.y:1-part.y)*vec3(held.yzw);
          break;
        }
      }
    }
    uvec3 all3=uvec3(min(sum,vec3(4e9))+.5);
    uint at3=causticTexel(0u,uvec2(pixel))*3u;
    light.data[at3]=all3.r;light.data[at3+1u]=all3.g;light.data[at3+2u]=all3.b;
    return;
  }
  uint pictures=CausticCells(c.cells).data[causticCellCount].z,first=0u;
  for(uint level=0u;level<causticLevels;++level) {
    uvec2 size=causticLevelSize(level);
    uint start=first;first+=size.x*size.y; // (causticTexel)
    if(level==0u||(pictures&(1u<<level))==0u)continue;
    vec2 at=(vec2(pixel)+.5)/float(causticLevelSide(level))-.5,base=floor(at),part=at-base;
    ivec2 last=ivec2(size)-1;
    // Its light alone first: most of a picture has none, and what the texels show costs more to look up.
    uvec2 texels[4];uvec3 lights[4];uint any3=0u;
    for(int k=0;k<4;++k) {
      texels[k]=uvec2(clamp(ivec2(base)+ivec2(k&1,k>>1),ivec2(0),last));
      uint at3=(start+texels[k].x+texels[k].y*size.x)*3u;
      lights[k]=uvec3(light.data[at3],light.data[at3+1u],light.data[at3+2u]);
      any3|=lights[k].r|lights[k].g|lights[k].b;
    }
    if(any3==0u)continue;
    vec3 held=vec3(0);float weights=0;
    for(int k=0;k<4;++k) {
      uvec4 seen=causticReceiver(c,level,texels[k]);
      if(seen.x==~0u||(seen.w&1u)!=0u)continue;
      vec3 d=uintBitsToFloat(seen.xyz)-p;
      float w=((k&1)!=0?part.x:1-part.x)*((k>>1)!=0?part.y:1-part.y)+1e-3;
      if(abs(dot(d,n))>.2*length(d)+causticPixelSize(p)||dot(unpackOctahedral(seen.w),n)<.7)w*=1e-3;
      held+=w*vec3(lights[k]);weights+=w;
    }
    if(weights>1e-4)sum+=held/weights;
  }
  if(all(equal(sum,vec3(0))))return;
  uint to=causticTexel(0u,uvec2(pixel))*3u;
  uvec3 add=uvec3(min(sum,vec3(4e9))+.5);
  light.data[to]+=add.r;light.data[to+1u]+=add.g;light.data[to+2u]+=add.b;
}
#endif
