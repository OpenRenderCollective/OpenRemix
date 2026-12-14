// OpenPBR Surface 1.1 (Academy Software Foundation,
// https://academysoftwarefoundation.github.io/OpenPBR): the layer equations
// of a surface with remixapi_MaterialOpenPbrEXT, evaluated where a hit is
// made (pathtrace.comp surfaceHit; brdf.glsl materialLobes shades by the
// result). Written to compile as C++ too (tests/pathtrace/openpbr.cpp):
// floats and whole vec3s only.
// The fuzz albedo is MaterialX's fit to Zeltner, Burley and Chiang,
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
  float baseWeight;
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
