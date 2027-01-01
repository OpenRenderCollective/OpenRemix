// Particle systems attached to instances (remixapi_InstanceInfoParticleSystemEXT):
// the layout every pass shares. particles/systems.cpp mirrors SystemFrame,
// scene/particle_systems.h the system and the particle.
struct SystemFrame {
  mat4 viewProjection;  // the world camera, as the frame's raster overlays
  vec4 camera;          // position; w: the clock, seconds
  vec4 right;           // world axes of the view; w: target width
  vec4 up;              // w: target height
  vec4 forward;         // w: exposure
  vec4 worldUp;         // w: how much of a particle's light is new this frame
  vec4 ambient;         // light without the cells; w: the scale of all light
  vec4 cellEye;         // the volumetric cells (pathtrace/shaders/volume.glsl): eye; w: a first-level cell, 0: none
  uvec4 cells;          // cells a side, levels; where the cells' stamps begin (uints, 0: none), this frame's
  vec4 depthScale;      // view depth = y / (depth - x); z: 1 when the scene's depth is bound; w: the most a glow shows
  uvec4 counts;         // births, capacity, the count this frame writes, 1: fill the reflection grid
  uvec4 display;        // displayColor's mode, peak and paper white nits (float bits)
  vec4 grid;            // the reflection grid's corner; w: its cell
};

const uint systemKeys = 16u;
struct System {
  vec4 size[systemKeys];     // smallest and largest width and height, as shares of a particle's scale
  uvec4 look[systemKeys];    // smallest and largest colour (RGBA8), spin (float bits, radians a second)
  vec4 acceleration;         // world; w: drag
  vec4 turbulence;           // acceleration, waves a unit, trail seconds, soft distance
  vec4 collision;            // thickness, restitution, then what a hit does (0 nothing, 1 bounce, 2 stop, 3 die)
  vec4 tint;                 // the material's colour; w: 1 blended over, 0 added
  vec4 emission;             // w: the step, seconds
  vec4 attractor;            // position; w: acceleration
  vec4 limit;                // largest speed along each axis (0: none); w: the attractor's radius
  uvec4 sheet;               // columns, rows, cell (0 first, 1 by life, 2 by chance), flips (bits: across, down)
  uvec4 flags;               // facing, texture, bits below
};
#define SYSTEM_ALIGN 1u
#define SYSTEM_TRAIL 2u
#define SYSTEM_HOLD_X 4u // and Y 8, Z 16
#define SYSTEM_LINEAR 32u // its colours are linear (system_color.glsl)
#include "system_color.glsl"

struct Particle {
  vec4 position;        // w: age
  vec4 velocity;        // w: life
  vec4 data;            // scale, rotation, chance (0..1), unused
  uvec4 light;          // light received (half floats in xy); z: the system; w: 1 once lit
};

#define DEPTH_BUCKETS 8192u
#define COARSE_BUCKETS 64u
#define SPRITES 32

#ifdef DRAW
#define WRITABLE readonly
#else
#define WRITABLE
#endif
layout(set=0,binding=0,std430) readonly buffer Frames { SystemFrame frame; System systems[]; };
layout(set=0,binding=2,std430) WRITABLE buffer Target { Particle target[]; };
layout(set=0,binding=4,std430) WRITABLE buffer Order { uint order[]; };

float chance(float seed, float salt) { return fract(sin(seed * 78.233 + salt * 12.9898) * 43758.5453); }
void systemKey(Particle p, out uint key, out float blend) {
  float t = clamp(p.position.w / max(p.velocity.w, 1e-6), 0.0, 1.0) * float(systemKeys - 1u);
  key = min(uint(t), systemKeys - 2u);
  blend = t - float(key);
}
vec2 systemSize(Particle p) {
  uint key;
  float blend;
  systemKey(p, key, blend);
  vec4 size = mix(systems[p.light.z].size[key], systems[p.light.z].size[key + 1u], blend);
  return mix(size.xy, size.zw, chance(p.data.z, 1.0)) * p.data.x;
}
vec4 systemColor(Particle p) {
  uint key;
  float blend;
  systemKey(p, key, blend);
  uvec2 a = systems[p.light.z].look[key].xy, b = systems[p.light.z].look[key + 1u].xy;
  float pick = chance(p.data.z, 2.0);
  return mix(mix(unpackUnorm4x8(a.x), unpackUnorm4x8(a.y), pick), mix(unpackUnorm4x8(b.x), unpackUnorm4x8(b.y), pick), blend);
}
vec3 unpackLight(uvec4 packed) { return vec3(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y).x); }
// What a glow shows, exposed: whole up to the display level, its hue kept.
vec3 systemGlow(uint system) {
  vec3 glow = systems[system].emission.rgb * frame.forward.w;
  float most = max(glow.r, max(glow.g, glow.b));
  return frame.depthScale.w > 0.0 && most > frame.depthScale.w ? glow * (frame.depthScale.w / most) : glow;
}
