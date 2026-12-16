#version 450
#extension GL_GOOGLE_include_directive : require
// A ghost's grid of rays (lens_flare.comp) where it meets the sensor, for a
// wavelength between two traced ones. Dispersion is smooth, so the rays
// between are as good as traced, and colours run into each other.
#include "lens_flare.glsl"
layout(set = 0, binding = 3, std430) readonly buffer Lights {
  uint candidateCount, activeCount, padding0, padding1;
  Light slots[maxSlots];
  Light flaring[maxSlots];
};
layout(set = 0, binding = 6, std430) readonly buffer Rays { Ray rays[]; };
layout(set = 0, binding = 7, std430) readonly buffer Meshes { Mesh meshes[]; };
layout(location = 0) out vec4 stops;    // the first two crossings of the stop
layout(location = 1) out vec3 stopClip; // the third; the clear radii's
layout(location = 2) out vec3 colour;
layout(location = 3) out flat float rotation;
layout(location = 5) out float soft; // texels between this slice and the next
layout(location = 4) out flat uint thrice; // the light crossed the stop three times, not once
// A cell's area on the sensor, by its diagonals.
float area(vec2 a, vec2 b, vec2 c, vec2 d) {
  const vec2 u = d - a, v = c - b;
  return .5 * abs(u.x * v.y - u.y * v.x);
}
// The grid's line that the mesh's is: all of them, or half, evenly about the middle.
uint line(uint at) { return settings.coarse == 0 ? at : 2 * at + uint(at >= settings.grid / 4); }
void main() {
  const Mesh drawn = meshes[settings.coarse * maxMeshes + gl_InstanceIndex];
  const uint wavelengths = wavelengthCount(), perLight = ghostCount() * wavelengths;
  const uint light = drawn.index / perLight, mesh = drawn.index % perLight;
  const uint ghost = mesh / wavelengths, wavelength = mesh % wavelengths;
  const uint n = settings.grid, base = drawn.index * n * n;
  // The large ghosts are smooth: every other ray of theirs will do.
  const uint across = settings.coarse != 0 ? n / 2 - 1 : n - 1;
  const uint cell = gl_VertexIndex / 6, column = cell % across, row = cell / across;
  const uint corners[4] =
      uint[4](base + line(row) * n + line(column), base + line(row) * n + line(column + 1),
              base + line(row + 1) * n + line(column), base + line(row + 1) * n + line(column + 1));
  // The cells' diagonals mirror each other across the plane of the light and
  // the axis, as the ghost does.
  const uint order[6] = uint[6](0, 1, 2, 2, 1, 3), mirrored[6] = uint[6](2, 3, 0, 0, 3, 1);
  const uint side = gl_VertexIndex % 6;
  const uint own = 2 * row < across ? order[side] : mirrored[side];
  const Ray ray = rays[corners[own]], next = rays[corners[own] + n * n];
  const float t = drawn.between;
  // A cell of a ghost in focus is smaller than a texel, and would be drawn or
  // missed as the light moved: it is widened about its middle to span three,
  // and dimmed by as much.
  vec2 low = vec2(1e30), high = vec2(-1e30);
  // Cells with a lost ray are not drawn.
  bool whole = true;
  vec2 cellAt[4];
  for (int i = 0; i < 4; ++i) {
    const vec2 at = mix(rays[corners[i]].sensor, rays[corners[i] + n * n].sensor, t);
    cellAt[i] = at;
    low = min(low, at);
    high = max(high, at);
    whole = whole && rays[corners[i]].clip >= 0 && rays[corners[i] + n * n].clip >= 0;
  }
  const float texel = settings.pixel * (settings.coarse != 0 ? float(settings.divisor) : 1.);
  soft = distance(ray.sensor, next.sensor) * drawn.apart / texel;
  const vec2 widening = max(3 * texel / max(high - low, vec2(1e-3 * texel)), vec2(1));
  stops = mix(vec4(unpackHalf2x16(ray.stops[0]), unpackHalf2x16(ray.stops[1])),
              vec4(unpackHalf2x16(next.stops[0]), unpackHalf2x16(next.stops[1])), t);
  stopClip = vec3(mix(unpackHalf2x16(ray.stops[2]), unpackHalf2x16(next.stops[2]), t), mix(ray.clip, next.clip, t));
  // The light's concentration runs between as the area does, less where this
  // cell is larger than that. It is never raised: a cell folded on itself has
  // next to no area, and would show as a speck.
  const float between = mix(area(rays[corners[0]].sensor, rays[corners[1]].sensor, rays[corners[2]].sensor,
                                 rays[corners[3]].sensor),
                            area(rays[corners[0] + n * n].sensor, rays[corners[1] + n * n].sensor,
                                 rays[corners[2] + n * n].sensor, rays[corners[3] + n * n].sensor),
                            t);
  const float least = 1e-5 * texel * texel;
  const float correction = min(max(between, least) / max(area(cellAt[0], cellAt[1], cellAt[2], cellAt[3]), least), 1.);
  const float density = ray.density > 0 && next.density > 0 ? correction / mix(1 / ray.density, 1 / next.density, t) : 0.;
  const Light source = flaring[light];
  const vec2 tangent = lightTangent(source);
  const float slope = length(tangent);
  const vec2 along = slope > 1e-6 ? tangent / slope : vec2(1, 0);
  rotation = settings.rotation - atan(along.y, along.x);
  const vec4 pair = lens[lensGhosts + ghost * ghostStride];
  thrice = uint(pair.x < lens[0].w && lens[0].w < pair.y);
  // Colour and reflectance together: a coating's differs much between them.
  colour = drawn.shown * density / (widening.x * widening.y) *
           mix(gapShare(wavelength) * ray.reflection * ghostColour(source, ghost, wavelength),
               gapShare(wavelength + 1) * next.reflection * ghostColour(source, ghost, wavelength + 1), t);
  const vec2 at = mix(.5 * (low + high), mix(ray.sensor, next.sensor, t), widening);
  const vec2 sensor = along * at.x + vec2(-along.y, along.x) * at.y;
  gl_Position = whole ? vec4(2 * sensor / (settings.pixel * vec2(settings.display)), 0, 1) : vec4(-2, -2, 0, 1);
}
