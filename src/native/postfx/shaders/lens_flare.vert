#version 450
#extension GL_GOOGLE_include_directive : require
// A ghost's grid of rays (lens_flare.comp) where it meets the sensor.
#include "lens_flare.glsl"
layout(set = 0, binding = 3, std430) readonly buffer Lights {
  uint candidateCount, activeCount, padding0, padding1;
  Light slots[maxSlots];
  Light flaring[maxSlots];
};
layout(set = 0, binding = 6, std430) readonly buffer Rays { Ray rays[]; };
layout(set = 0, binding = 7, std430) readonly buffer Meshes { Mesh meshes[]; };
layout(location = 0) out vec4 stops;    // the first two crossings of the stop
layout(location = 1) out vec4 stopClip; // the third; the clear radii's; the ray's share of the light
layout(location = 2) out flat vec3 colour;
layout(location = 3) out flat float rotation;
layout(location = 4) out flat uint thrice; // the light crossed the stop three times, not once
void main() {
  const Mesh drawn = meshes[settings.coarse * maxMeshes + gl_InstanceIndex];
  const uint wavelengths = wavelengthCount(), perLight = ghostCount() * wavelengths;
  const uint light = drawn.index / perLight, mesh = drawn.index % perLight;
  const uint ghost = mesh / wavelengths, wavelength = mesh % wavelengths;
  const uint n = settings.grid, base = drawn.index * n * n;
  const uint cell = gl_VertexIndex / 6, corner = base + cell / (n - 1) * n + cell % (n - 1);
  const uint corners[4] = uint[4](corner, corner + 1, corner + n, corner + n + 1);
  // The cells' diagonals mirror each other across the plane of the light and
  // the axis, as the ghost does.
  const uint order[6] = uint[6](0, 1, 2, 2, 1, 3), mirrored[6] = uint[6](2, 3, 0, 0, 3, 1);
  const uint side = gl_VertexIndex % 6;
  const Ray ray = rays[corners[cell / (n - 1) < n / 2 ? order[side] : mirrored[side]]];
  // A cell of a ghost in focus is smaller than a texel, and would be drawn or
  // missed as the light moved: it is widened about its middle to span three,
  // and dimmed by as much.
  vec2 low = rays[corner].sensor, high = low;
  for (int i = 1; i < 4; ++i) {
    low = min(low, rays[corners[i]].sensor);
    high = max(high, rays[corners[i]].sensor);
  }
  const float texel =
      settings.pixel * float(settings.display.x) / settings.target.x * (settings.coarse != 0 ? 4. : 1.);
  const vec2 widening = max(3 * texel / max(high - low, vec2(1e-3 * texel)), vec2(1));
  stops = vec4(unpackHalf2x16(ray.stops[0]), unpackHalf2x16(ray.stops[1]));
  stopClip = vec4(unpackHalf2x16(ray.stops[2]), ray.clip, ray.reflection * ray.density);
  const Light source = flaring[light];
  const vec2 tangent = lightTangent(source);
  const float slope = length(tangent);
  const vec2 along = slope > 1e-6 ? tangent / slope : vec2(1, 0);
  rotation = settings.rotation - atan(along.y, along.x);
  const vec4 pair = lens[lensGhosts + ghost * ghostStride];
  thrice = uint(pair.x < lens[0].w && lens[0].w < pair.y);
  colour = drawn.shown / (widening.x * widening.y) * ghostColour(source, ghost, wavelength);
  // Cells with a lost ray are not drawn.
  bool whole = true;
  for (int i = 0; i < 4; ++i)
    whole = whole && rays[corners[i]].clip >= 0;
  const vec2 at = mix(.5 * (low + high), ray.sensor, widening);
  const vec2 sensor = along * at.x + vec2(-along.y, along.x) * at.y;
  gl_Position = whole ? vec4(2 * sensor / (settings.pixel * vec2(settings.display)), 0, 1) : vec4(-2, -2, 0, 1);
}
