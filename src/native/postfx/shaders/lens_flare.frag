#version 450
#extension GL_GOOGLE_include_directive : require
#include "lens_flare.glsl"
layout(location = 0) in vec4 stops;
layout(location = 1) in vec4 stopClip;
layout(location = 2) in flat vec3 colour;
layout(location = 3) in flat float rotation;
layout(location = 4) in flat uint thrice;
layout(location = 0) out vec4 result;
// Distance from the axis as a fraction of the blades' opening that way: the
// convolution bloom's aperture.
float blades(vec2 p) {
  const float r = length(p);
  if (settings.blades < 3)
    return r;
  const float sector = 2 * pi / settings.blades;
  const float offset = mod((r > 0 ? atan(p.y, p.x) : 0.) - rotation, sector) - .5 * sector;
  return r / mix(cos(.5 * sector) / cos(offset), 1., settings.roundness);
}
void main() {
  float edge = max(blades(stops.xy), stopClip.z);
  if (thrice != 0)
    edge = max(edge, max(blades(stops.zw), blades(stopClip.xy)));
  const float open = clamp((1 - edge) / max(fwidth(edge), 1e-4) + .5, 0., 1.);
  result = vec4(min(colour * max(stopClip.w, 0.) * open, vec3(16384)), 0);
}
