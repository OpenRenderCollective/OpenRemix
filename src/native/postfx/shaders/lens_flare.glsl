// Lens flares (postfx/lens_flare.cpp): what their passes share.
const float pi = 3.14159265358979;
// Mirrored by postfx/lens_flare.cpp.
layout(push_constant) uniform Settings {
  uvec2 display;
  uint tile;             // a tile's side in display pixels
  uint grid;             // rays along each side of a ghost's grid (a multiple of 8)
  float threshold, knee; // after exposure
  float limit;           // luminance before exposure, 0: none
  float exposure;        // the manual exposure
  uint automatic;        // the automatic exposure applies too
  uint lights;           // the most lights flaring at once
  float attack, release; // how far a light's flux moves toward a brighter and a dimmer one this frame
  uint reset;            // nothing before this frame: lights start at their full flux
  float blades, roundness, rotation;
  float openness;        // the blades' opening, a fraction of the stop's circle
  float pixel;           // millimetres of the sensor per display pixel
  vec2 target;           // pixels of the flare image
  float faintest;        // radiance, after the automatic exposure, below which a ghost is not drawn
  uint coarse;           // drawing the large ghosts (1) or the rest (0)
  uint divisor;          // display pixels per texel of the large ghosts' image
  uint padding0;
} settings;

const uint maxSlots = 8, maxCandidates = 512;
const uint maxSlices = 16;
const uint maxMeshes = 8 * 128 * 4 * maxSlices; // lights x ghosts x gaps between wavelengths x slices
struct Light {
  vec4 at;   // xy: display pixels; w: its flux when last seen
  vec4 flux; // rgb: radiance summed over its pixels; w: luminance
};

// The lens (postfx/lens.h's Model), packed by postfx/lens_flare.cpp:
//   0 focal length, the sensor's z, the greatest tangent, the stop's surface
//   1 surfaces, ghosts, wavelengths, angles
//   2 per wavelength: its linear BT.709 weights, nanometres
//   9 per wavelength: normalization; the coatings' strength
//  16 per surface: z, radius, clear radius, coating (nm)
//  80 per medium: its index at wavelengths 0-3, then 4-6
// 210 per ghost: the reflecting surfaces; transmission at wavelengths 0-3, 4-6;
//     per angle, the entrance bounds x0, x1, y
layout(set = 0, binding = 5, std430) readonly buffer Lens { vec4 lens[]; };
const uint lensColour = 2, lensNormalization = 9, lensSurfaces = 16, lensMedia = 80, lensGhosts = 210, ghostStride = 19,
           ghostBounds = 3;
uint ghostCount() { return uint(lens[1].y); }
uint wavelengthCount() { return uint(lens[1].z); }

// A traced ray, in the light's frame (the light in the direction of +x).
struct Ray {
  vec2 sensor;      // millimetres
  uint stops[3];    // where it crossed the stop, in its radii (half floats)
  float reflection; // the product of its two reflectances
  float clip;       // the greatest distance from the axis, in a surface's clear radii; negative: no ray
  float density;    // the entrance plane's area per area of the sensor
};
// A light's share of a ghost's colour per unit of concentration (Ray's
// reflection x density): its flux in its direct image over the light the open
// pupil lets in.
vec3 ghostColour(Light light, uint ghost, uint wavelength) {
  const float transmission = lens[lensGhosts + ghost * ghostStride + 1 + wavelength / 4][wavelength % 4];
  return light.flux.rgb * settings.pixel * settings.pixel * lens[lensColour + wavelength].rgb *
         (lens[lensNormalization + wavelength].x / settings.openness * transmission);
}
// A mesh to draw: one slice of the spectrum between two traced wavelengths.
struct Mesh {
  uint index;     // the traced mesh of the first of them; the second's follows it
  float shown;    // how visible it is (0..1), over the slices that share the gap
  float between;  // where it stands between them (0..1)
  float apart;    // how far from one slice to the next, a fraction of the gap
};
// A traced wavelength's part in the gaps beside it: those at the ends have one
// gap, not two, and every wavelength's parts must add up to all of it.
float gapShare(uint wavelength) { return wavelength == 0 || wavelength + 1 == wavelengthCount() ? 2. : 1.; }
// A light's slope through the lens: the frame is the sensor, the light where
// its direct image falls.
vec2 lightTangent(Light light) { return (light.at.xy - .5 * vec2(settings.display)) * settings.pixel / lens[0].x; }
