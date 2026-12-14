// The OpenPBR layer equations of the path tracer (openpbr.glsl), compiled as
// C++ with a minimal vector adapter so the checks run the shader's own code.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
using std::abs;
using std::clamp;
using std::exp;
using std::max;
using std::min;
using std::pow;
using std::sqrt;
struct vec3 {
  float x, y, z;
  vec3() = default;
  explicit vec3(float v) : x(v), y(v), z(v) {}
  vec3(float a, float b, float c) : x(a), y(b), z(c) {}
};
vec3 operator+(vec3 a, vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
vec3 operator-(vec3 a, vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
vec3 operator*(vec3 a, vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
vec3 operator/(vec3 a, vec3 b) { return {a.x / b.x, a.y / b.y, a.z / b.z}; }
vec3 operator*(vec3 a, float b) { return {a.x * b, a.y * b, a.z * b}; }
float dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
vec3 cross(vec3 a, vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float inversesqrt(float v) { return 1 / sqrt(v); }
vec3 normalize(vec3 a) { return a * inversesqrt(dot(a, a)); }
vec3 max(vec3 a, vec3 b) { return {max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)}; }
float mix(float a, float b, float t) { return a * (1 - t) + b * t; }
vec3 mix(vec3 a, vec3 b, float t) { return a * (1 - t) + b * t; }
#include "pathtrace/shaders/openpbr.glsl"
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
Layers defaults() {
  Layers l;
  l.specularColor = vec3(1);
  l.specularWeight = 1;
  l.specularF0 = .04f;
  l.coatColor = vec3(1);
  l.coat = 0;
  l.coatRoughness = 0;
  l.coatIor = 1.6f;
  l.coatDarkening = 1;
  l.fuzzColor = vec3(1);
  l.fuzz = 0;
  l.fuzzRoughness = .5f;
  l.baseWeight = 1;
  return l;
}
int main() {
  Layers l = defaults();
  require(abs(openF0(1.5f) - .04f) < 1e-6f && openF0(1) == 0, "Index 1.5 is not 4% reflectance");
  require(abs(openSchlick(.04f, 1) - .04f) < 1e-7f && abs(openSchlick(.04f, 0) - 1) < 1e-6f, "Schlick's ends");
  // A coat widens the reflections under it, never past 1, and not without it.
  l = defaults();
  require(openCoatedRoughness(.3f, l) == .3f, "No coat changed the roughness");
  l.coat = 1;
  for (float base : {0.f, .3f, 1.f})
    for (float coat : {0.f, .5f, 1.f}) {
      l.coatRoughness = coat;
      const float r = openCoatedRoughness(base, l);
      require(r >= base - 1e-6f && r <= 1.0001f && (coat > 0 || abs(r - base) < 1e-6f), "Coat roughening");
    }
  // What a coat passes: all of it without a coat; never more than what its
  // surface leaves; its colour at normal incidence, deeper at grazing.
  l = defaults();
  {
    const vec3 none = openCoatUnder(l, .5f, .7f, vec3(.5f)) - vec3(1);
    require(dot(none, none) < 1e-10f, "No coat took light");
  }
  l.coat = 1;
  l.coatColor = vec3(.5f, 1, .25f);
  for (float no : {.05f, .5f, 1.f})
    for (float albedo : {0.f, .5f, 1.f})
      for (float darkening : {0.f, 1.f}) {
        l.coatDarkening = darkening;
        const float coatAlbedo = .1f;
        const vec3 under = openCoatUnder(l, coatAlbedo, no, vec3(albedo));
        require(under.x >= 0 && under.y >= 0 && under.z >= 0 && under.y <= 1 - coatAlbedo + 1e-5f &&
                    under.x <= under.y + 1e-6f && under.z <= under.x + 1e-6f,
                "A coat passed more than it may, or lost its tint's order");
      }
  l.coatDarkening = 0;
  {
    const vec3 normal = openCoatUnder(l, 0, 1, vec3(.5f)), grazing = openCoatUnder(l, 0, .1f, vec3(.5f));
    require(abs(normal.x - .5f) < 1e-5f && abs(normal.z - .25f) < 1e-5f && abs(normal.y - 1) < 1e-6f,
            "coat_color is not the tint at normal incidence");
    require(grazing.x < normal.x && grazing.z < normal.z, "The tint does not deepen at grazing");
  }
  // Darkening: none over a white base, some over a dark one.
  l.coatColor = vec3(1);
  l.coatDarkening = 1;
  require(abs(openCoatUnder(l, 0, 1, vec3(1)).x - 1) < 1e-5f, "A white base darkened under a clear coat");
  require(openCoatUnder(l, 0, 1, vec3(.2f)).x < .8f, "A dark base did not darken under a coat");
  // The fuzz's albedo is a reflectance, and a sheen: more at grazing angles.
  for (float roughness : {.01f, .25f, .5f, .75f, 1.f}) {
    float last = 2;
    for (float mu : {.05f, .3f, .7f, 1.f}) {
      const float albedo = openFuzzAlbedo(mu, roughness);
      require(albedo >= 0 && albedo <= 1 && albedo <= last + 1e-6f, "Fuzz albedo is not a sheen's");
      last = albedo;
    }
  }
  require(openFuzzAlbedo(.05f, .5f) > .5f && openFuzzAlbedo(1, .5f) < .05f, "Fuzz albedo off its fit");
  // The fuzz's lobe is a density over the hemisphere: it integrates to 1
  // (grid integration: the narrowest lobes are left to the fit's authors).
  for (float roughness : {.25f, .5f, 1.f})
    for (float mu : {.2f, .6f, 1.f}) {
      double sum = 0;
      const int steps = 512;
      for (int i = 0; i < steps; ++i)
        for (int j = 0; j < steps; ++j) {
          const float z = (i + .5f) / steps, phi = 6.2831853f * (j + .5f) / steps, r = sqrt(1 - z * z);
          sum += openFuzzLobe(vec3(r * std::cos(phi), r * std::sin(phi), z), mu, roughness);
        }
      sum *= 6.2831853 / (double(steps) * steps);
      require(sum > .9 && sum < 1.02, "The fuzz lobe is not a density over the hemisphere");
    }
  // The base's Fresnel: f0 head-on; a dielectric's is specular_color times
  // Schlick's; a metal's reaches 1 at grazing and, tinted, specular_color
  // times Schlick's at 82 degrees (cosine 1/7).
  {
    const vec3 f0(.9f, .6f, .2f), tint(.5f, .25f, 1);
    const auto near = [](vec3 a, vec3 b) { return abs(a.x - b.x) + abs(a.y - b.y) + abs(a.z - b.z) < 3e-4f; };
    require(near(openFresnel(f0, tint, 1, 1), f0) && near(openFresnel(f0, tint, 1, 0), vec3(1)),
            "A tinted metal's reflectance is not f0 head-on or 1 at grazing");
    for (float mu : {.1f, .5f, .9f})
      require(near(openFresnel(f0, vec3(1), 1, mu),
                   vec3(openSchlick(f0.x, mu), openSchlick(f0.y, mu), openSchlick(f0.z, mu))),
              "An untinted metal is not Schlick's");
    const float edge = 1 / 7.f;
    require(near(openFresnel(f0, tint, 1, edge),
                 tint * vec3(openSchlick(f0.x, edge), openSchlick(f0.y, edge), openSchlick(f0.z, edge))),
            "specular_color is not a metal's tint at 82 degrees");
    for (float mu : {.1f, .5f, 1.f})
      require(near(openFresnel(tint * .04f, tint, 0, mu), tint * openSchlick(.04f, mu)),
              "A dielectric's reflectance is not specular_color times Schlick's");
  }
  // Anisotropy: none leaves the alpha, all of it takes the tangent's to
  // sqrt(2) times it, never past 1.
  require(abs(openTangentAlpha(.25f, 0) - .25f) < 1e-7f && abs(openTangentAlpha(.25f, 1) - .25f * sqrt(2.f)) < 1e-6f &&
              openTangentAlpha(.9f, 1) == 1,
          "The tangent's alpha is off OpenPBR's");
  std::puts("OpenPBR layers passed");
}
