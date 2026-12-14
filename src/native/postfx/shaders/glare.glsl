// Convolution bloom (postfx/convolution.h): the part of a colour that spreads
// through the glare kernel. Shared by the convolution's prefilter, which
// spreads it, and the composite, which takes it away from the pixel it left,
// so the glare moves light rather than adding it.
//   limit      luminance cap (0: none), against single-pixel fireflies that
//              would otherwise flicker as whole starbursts
//   threshold  luminance below which nothing spreads (0: all of it)
//   knee       the soft transition around the threshold, a fraction of it
vec3 glareSource(vec3 color, float threshold, float knee, float limit) {
  if (any(isnan(color)) || any(isinf(color)))
    return vec3(0);
  color = max(color, vec3(0));
  float luminance = dot(color, vec3(.2126, .7152, .0722));
  if (limit > 0 && luminance > limit) {
    color *= limit / luminance;
    luminance = limit;
  }
  if (threshold <= 0)
    return color;
  // Quadratic from threshold - width up to threshold + width, where it meets
  // the straight line luminance - threshold.
  float width = max(knee * threshold, 1e-5);
  float ramp = clamp(luminance - threshold + width, 0., 2 * width);
  float spread = max(ramp * ramp / (4 * width), luminance - threshold);
  return color * (spread / max(luminance, 1e-6));
}
