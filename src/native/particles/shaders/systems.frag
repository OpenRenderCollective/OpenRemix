#version 450
// A particle system's sprite, faded where it nears the scene's opaque depth.
// Output is premultiplied; a particle added to the picture covers nothing.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#define DRAW 1
#include "systems.glsl"
layout(set=1,binding=0) uniform sampler2D sceneDepth;
layout(set=1,binding=1) uniform sampler2D sprites[SPRITES];
layout(location=0) in vec4 color;
layout(location=1) in vec2 texcoord;
layout(location=2) flat in uvec2 sprite;
layout(location=3) flat in float softScale;
layout(location=0) out vec4 result;

void main() {
  vec4 texel = texture(sprites[nonuniformEXT(sprite.x)], texcoord) * color;
  if (frame.depthScale.z != 0.0 && softScale > 0.0) {
    float scene = frame.depthScale.y / (texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r - frame.depthScale.x);
    texel.a *= clamp((scene - 1.0 / gl_FragCoord.w) * softScale, 0.0, 1.0);
  }
  if (texel.a <= 1.0 / 1024.0) discard;
  result = vec4(texel.rgb * texel.a, sprite.y != 0u ? texel.a : 0.0);
}
