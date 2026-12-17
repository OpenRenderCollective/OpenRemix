// OpenPBR Surface 1.1 (Academy Software Foundation,
// https://academysoftwarefoundation.github.io/OpenPBR): the layer equations
// of a surface with remixapi_MaterialOpenPbrEXT, evaluated where a hit is
// made (pathtrace.comp surfaceHit; brdf.glsl materialLobes shades by the
// result). Written to compile as C++ too (tests/pathtrace/openpbr.cpp):
// floats and whole vec3s only.
// The fuzz albedo and lobe are MaterialX's fits to Zeltner, Burley and Chiang,
// "Practical Multiple-Scattering Sheen Using Linearly Transformed Cosines"
// (2022), adapted from MaterialX's mx_microfacet_sheen.glsl (Apache-2.0;
// LICENSE-materialx.txt).
// specularF0: the dielectric base's reflectance at normal incidence
// (frame_tables.h layerFields: by specular_ior, relative to the coat's
// index under one, times specular_weight).
struct Layers {
  vec3 specularColor; float specularWeight; float specularF0;
  vec3 coatColor; float coat; float coatRoughness; float coatIor; float coatDarkening;
  vec3 fuzzColor; float fuzz; float fuzzRoughness;
  float baseWeight; float anisotropy;
  float diffuseRoughness; float coatAnisotropy;
};
float openSquare(float v) { return v*v; }
// A dielectric's reflectance at normal incidence, by its index over the
// medium's above it.
float openF0(float eta) { return openSquare((eta-1)/(eta+1)); }
float openSchlick(float f0,float mu) {
  float m=clamp(1-mu,0.f,1.f),m2=m*m;
  return f0+(1-f0)*m2*m2*m;
}
// The specular roughness under a coat: the coat's roughness widens the
// reflections seen through it.
float openCoatedRoughness(float roughness,Layers l) {
  float r4=openSquare(openSquare(roughness))+2*openSquare(openSquare(l.coatRoughness));
  return mix(roughness,sqrt(sqrt(min(1.f,r4))),l.coat);
}
// What the coat passes of the layers under it, seen at cosine no: what its
// surface does not reflect (coatAlbedo), tinted by the path through it
// (coat_color: the tint seen at normal incidence; the light's path in taken
// as the view's out), and darkened by the light the coat's underside returns
// to the base (coat_darkening; baseAlbedo: the reflectance of the base).
vec3 openCoatUnder(Layers l,float coatAlbedo,float no,vec3 baseAlbedo) {
  float inside=1/(l.coatIor*l.coatIor);
  float path=1/sqrt(1-(1-no*no)*inside);
  vec3 tint=vec3(pow(l.coatColor.x,path),pow(l.coatColor.y,path),pow(l.coatColor.z,path));
  float k=1-(1-openF0(l.coatIor))*inside;
  vec3 dark=vec3(1-k)/(vec3(1)-baseAlbedo*k);
  return mix(vec3(1),tint*(1-coatAlbedo),l.coat)*mix(vec3(1),dark,l.coat*l.coatDarkening);
}
// The fuzz layer's directional albedo seen at cosine x, roughness y.
float openFuzzAlbedo(float x,float y) {
  y=clamp(y,.01f,1.f);
  float s=y*(.0206607f+1.58491f*y)/(.0379424f+y*(1.32227f+y));
  float m=y*(-.193854f+y*(-1.14885f+y*(1.7932f-.95943f*y*y)))/(.046391f+y);
  float o=y*(.000654023f+(-.0207818f+.119681f*y)*y)/(1.26264f+y*(-1.92021f+y));
  return clamp(exp(-.5f*openSquare((x-m)/s))/(s*2.5066283f)+o,0.f,1.f);
}
// The fuzz layer's lobe (Zeltner's linearly transformed cosine, MaterialX's
// fits to its matrix): the density of the light arriving along w, the cosine
// included, w in the basis of the view's tangent (x), y and the normal (z);
// it integrates to 1 over the hemisphere. no: the view's cosine.
float openFuzzLobe(vec3 w,float no,float roughness) {
  float y=clamp(roughness,.01f,1.f);
  float a=(2.58126f*no+.813703f*y)*y/(1+.310327f*no*no+2.60994f*no*y);
  float b=sqrt(1-no)*(y-1)*y*y*y/(.0000254053f+1.71228f*no-1.71506f*no*y+1.34174f*y*y);
  vec3 o=vec3(a*w.x+b*w.z,a*w.y,w.z);
  return max(o.z,0.f)*.31830989f*openSquare(a/dot(o,o));
}
// The base's reflectance at cosine mu to the microfacet normal. f0: at
// normal incidence, dielectric and metal mixed by metalness (surfaceHit).
// A dielectric's is Schlick's times specular_color; a metal's is the F82-tint
// model (Kutz, Hasan and Edmondson, "Novel aspects of the Adobe Standard
// Material", 2023): Schlick's, less a dip that makes the reflectance at 82
// degrees specular_color times Schlick's. (The dip is taken from the mixed
// f0: exact for a metal and for a dielectric.)
vec3 openFresnel(vec3 f0,vec3 color,float metal,float mu) {
  float m=clamp(1-mu,0.f,1.f),m2=m*m,m5=m2*m2*m;
  vec3 dip=(f0*.53734f+vec3(.46266f))*(vec3(1)-color)*(metal*17.6514f*mu*m5*m);
  return max(f0+(mix(color,vec3(1),metal)-f0)*m5-dip,vec3(0));
}
// specular_roughness_anisotropy: the GGX alpha along the tangent, by the
// isotropic one (the roughness squared); the one across it is that times
// 1-anisotropy.
float openTangentAlpha(float alpha,float anisotropy) {
  return min(1.f,alpha*sqrt(2/(1+openSquare(1-anisotropy))));
}
