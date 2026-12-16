#version 450
#extension GL_GOOGLE_include_directive : require
// Lens flares over a frame that is already tone mapped (postfx/lens_flare_over.h):
// back through displayColor's curve and the contrast to exposed light, where
// the flare is added, and forward again. What the composite would have shown,
// had it known of the pixel.
#include "../../pathtrace/shaders/display.glsl"
#include "composite.glsl"
layout(set = 0, binding = 0) uniform sampler2D frame;
layout(push_constant) uniform Settings { uint display; float peakNits; float paperWhiteNits; } settings;
layout(location = 0) out vec4 result;
// The inverse of reinhardPiecewiseSmooth, whose s is 0 at the anchor and near
// 1 soon after it: each step shrinks the error more than tenfold.
float untoned(float y, float peak, float anchor) {
  if (y <= anchor)
    return y;
  const float range = peak - anchor;
  const float u = min((y - anchor) / range, .9995);
  float t = u / (1 - u);
  for (int i = 0; i < 4; ++i)
    t = u / (1 - u * exp(-.01 / (t * t)));
  return anchor + range * t;
}
vec3 undisplayed(vec3 color) {
  color = gammaDecodeSafe(color, 2.2);
  if ((settings.display & displayNoPrism) != 0u)
    return color;
  const float peak = (settings.display & displayHdr10) != 0u ? settings.peakNits / settings.paperWhiteNits : 1.0;
  const bool bt709 = (settings.display & displayPrismBt709) != 0u;
  if (!bt709)
    color = inset * color;
  color = vec3(untoned(color.r, peak, .18), untoned(color.g, peak, .18), untoned(color.b, peak, .18));
  return bt709 ? color : outset * color;
}
void main() {
  const ivec2 pixel = ivec2(gl_FragCoord.xy);
  const vec3 flare = exposed(flareLight(postSettings.flare.y, gl_FragCoord.xy / vec2(textureSize(frame, 0))));
  // Too faint for a display's darkest step: the pixel stays exactly as it was.
  if (max(flare.r, max(flare.g, flare.b)) < 1.0 / 65536)
    discard;
  vec3 color = undisplayed(texelFetch(frame, pixel, 0).rgb);
  const float power = postSettings.values.w;
  if (power > 0)
    color = pow(max(color, vec3(0)) / .18, vec3(1 / power)) * .18;
  color = contrasted(color + flare);
  result = vec4(displayColor(color, settings.display, settings.peakNits, settings.paperWhiteNits), 1);
}
