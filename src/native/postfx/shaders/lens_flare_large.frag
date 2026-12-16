#version 450
// The large ghosts, drawn at a quarter of the flare image's size, smoothed by
// a cubic B-spline (four bilinear taps), so that their edges show no texels.
layout(set = 0, binding = 8) uniform sampler2D large;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 result;
void main() {
  const vec2 size = vec2(textureSize(large, 0)), at = uv * size - .5, base = floor(at), f = at - base;
  const vec2 w0 = (1 - f) * (1 - f) * (1 - f) / 6, w1 = (4 - 6 * f * f + 3 * f * f * f) / 6;
  const vec2 w3 = f * f * f / 6, w2 = 1 - w0 - w1 - w3, g0 = w0 + w1, g1 = w2 + w3;
  const vec2 low = (base - .5 + w1 / g0) / size, high = (base + 1.5 + w3 / g1) / size;
  result = vec4(g0.y * (g0.x * textureLod(large, low, 0).rgb + g1.x * textureLod(large, vec2(high.x, low.y), 0).rgb) +
                    g1.y * (g0.x * textureLod(large, vec2(low.x, high.y), 0).rgb + g1.x * textureLod(large, high, 0).rgb),
                0);
}
