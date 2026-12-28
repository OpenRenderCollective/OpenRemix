#version 450
// REMIXAPI_SPRITE_LINEAR_ADD_EXT (raster/linear_add.cpp): the summed light of
// a layer's flagged additive sprites, added to the frame below them. The frame
// holds display values (gamma 2.2): decoded, added to and encoded again.
layout(location=0) out vec4 result;
layout(set=0,binding=0) uniform sampler2D light;
layout(set=1,binding=0) uniform sampler2D frame; // the target, copied
void main() {
  ivec2 pixel = ivec2(gl_FragCoord.xy);
  vec3 sum = texelFetch(light, pixel, 0).rgb;
  if (max(sum.r, max(sum.g, sum.b)) <= 0.0) discard; // the frame, untouched
  vec3 below = max(texelFetch(frame, pixel, 0).rgb, vec3(0));
  result = vec4(pow(pow(below, vec3(2.2)) + sum, vec3(1.0 / 2.2)), 1.0);
}
