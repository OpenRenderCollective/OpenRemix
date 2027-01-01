#version 450
// A particle system's billboards, far to near in one draw: six vertices per
// particle. Lit colours go through the frame's tone curve; a glow's strength
// does and its colour follows, so a bright orange stays orange.
#extension GL_GOOGLE_include_directive : require
#define DRAW 1
#include "systems.glsl"
#include "../../pathtrace/shaders/display.glsl"
layout(location=0) out vec4 color;           // display colour; w: opacity
layout(location=1) out vec2 texcoord;
layout(location=2) flat out uvec2 sprite;    // texture, 1 blended over
layout(location=3) flat out float softScale; // 1 / soft distance (0: hard)

vec3 unitOr(vec3 v, vec3 other) { return dot(v, v) > 1e-12 ? normalize(v) : other; }
void main() {
  Particle p = target[order[gl_InstanceIndex]];
  uint s = p.light.z;
  uvec4 sheet = systems[s].sheet, flags = systems[s].flags;
  vec4 vertex = systemColor(p);
  bool linear = (flags.z & SYSTEM_LINEAR) != 0u;
  vec3 lit = displayColor(systemLinear(vertex.rgb, linear) * systems[s].tint.rgb * unpackLight(p.light) * frame.forward.w,
                          frame.display.x, uintBitsToFloat(frame.display.y), uintBitsToFloat(frame.display.z));
  vec3 glow = systemGlow(s);
  if (any(greaterThan(glow, vec3(0))))
    lit += systemEncoded(vertex.rgb, linear) *
           displayColor(glow, frame.display.x, uintBitsToFloat(frame.display.y), uintBitsToFloat(frame.display.z));
  color = vec4(lit, vertex.a);

  vec3 centre = p.position.xyz, right = frame.right.xyz, up = frame.up.xyz;
  if (flags.x == 1u) { // upright, turned to the camera
    vec3 to = frame.camera.xyz - centre;
    up = frame.worldUp.xyz;
    right = unitOr(cross(up, to), right);
  } else if (flags.x == 2u) { // facing the camera's position
    vec3 to = unitOr(frame.camera.xyz - centre, -frame.forward.xyz);
    right = unitOr(cross(frame.worldUp.xyz, to), right);
    up = cross(to, right);
  } else if (flags.x == 3u) { // flat on the ground
    vec3 n = frame.worldUp.xyz;
    right = normalize(abs(n.z) < .98 ? cross(vec3(0, 0, 1), n) : vec3(1, 0, 0));
    up = cross(n, right);
  }
  const vec2 corners[6] = vec2[6](vec2(-.5, -.5), vec2(.5, -.5), vec2(.5, .5), vec2(-.5, -.5), vec2(.5, .5), vec2(-.5, .5));
  vec2 q = corners[gl_VertexIndex % 6], size = systemSize(p);
  vec2 heading = vec2(dot(p.velocity.xyz, right), dot(p.velocity.xyz, up));
  float speed = length(heading);
  vec2 turn = vec2(cos(p.data.y), sin(p.data.y)); // the quad's own up, as (up, across)
  if ((flags.z & (SYSTEM_ALIGN | SYSTEM_TRAIL)) != 0u) turn = speed > 1e-6 ? vec2(heading.y, -heading.x) / speed : vec2(1, 0);
  // A trail: the far edge stays behind along the way it came.
  float tail = (flags.z & SYSTEM_TRAIL) != 0u && q.y < 0.0 ? speed * systems[s].turbulence.z : 0.0;
  // Thinner than a pixel and a half: widened, and fainter by as much.
  vec4 middle = frame.viewProjection * vec4(centre, 1.0);
  vec4 side = frame.viewProjection * vec4(centre + frame.right.xyz * (.5 * size.x), 1.0);
  if (middle.w > 0.0 && side.w > 0.0) {
    float across = abs(side.x / side.w - middle.x / middle.w) * .5 * frame.right.w;
    if (across > 0.0 && across < .75) {
      float widen = .75 / across;
      size.x *= widen;
      color.a /= widen;
      if ((flags.z & SYSTEM_TRAIL) == 0u) {
        size.y *= widen;
        color.a /= widen;
      }
    }
  }
  vec2 local = vec2(q.x * size.x, q.y * size.y - tail);
  vec2 plane = vec2(local.x * turn.x - local.y * turn.y, local.x * turn.y + local.y * turn.x);
  gl_Position = frame.viewProjection * vec4(centre + right * plane.x + up * plane.y, 1.0);

  uvec2 cells = max(sheet.xy, uvec2(1));
  uint total = cells.x * cells.y, cell = 0u;
  if (sheet.z == 1u) cell = uint(clamp(p.position.w / p.velocity.w, 0.0, 1.0) * float(total));
  if (sheet.z == 2u) cell = uint(chance(p.data.z, 4.0) * float(total));
  cell = min(cell, total - 1u);
  vec2 uv = vec2(q.x, -q.y);
  if ((sheet.w & 1u) != 0u && chance(p.data.z, 5.0) < .5) uv.x = -uv.x;
  if ((sheet.w & 2u) != 0u && chance(p.data.z, 6.0) < .5) uv.y = -uv.y;
  texcoord = (uv + .5 + vec2(cell % cells.x, cell / cells.x)) / vec2(cells);
  sprite = uvec2(flags.y, systems[s].tint.w > .5 ? 1u : 0u);
  softScale = systems[s].turbulence.w > 0.0 ? 1.0 / systems[s].turbulence.w : 0.0;
}
