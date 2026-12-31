#version 450
// The raw light output (runtime/raw_light.cpp): the frame before exposure,
// bloom and tone mapping, and its depth in the host's convention, into the
// host's textures.
layout(set=0,binding=0) uniform sampler2D sceneColor; // linear light; a: device depth with depthInAlpha
layout(set=0,binding=1) uniform sampler2D sceneDepth; // r: device depth (0 near, 1 nothing hit)
layout(push_constant) uniform Settings {
  vec2 size;        // the host's textures, pixels
  float colorScale;
  float miss;       // the host's depth where nothing was hit
  vec2 source;      // device depth = x + y / w
  vec2 target;      // the host's = x + y / w
  uint flags;
} settings;
const uint depthInAlpha=1u,viewDistance=2u,noDepth=4u;
layout(location=0) out vec4 outColor;
layout(location=1) out float outDepth;
// Scene light that a 16-bit float holds: no NaN, infinity or negative value.
vec3 finite(vec3 c) {
  c*=settings.colorScale;
  return mix(clamp(c,vec3(0),vec3(65504)),vec3(0),isnan(c));
}
vec3 colorAt(ivec2 p,ivec2 size) { return finite(texelFetch(sceneColor,clamp(p,ivec2(0),size-1),0).rgb); }
void main() {
  const vec2 uv=gl_FragCoord.xy/settings.size;
  const ivec2 size=textureSize(sceneColor,0);
  if(vec2(size)==settings.size) {
    outColor=vec4(colorAt(ivec2(gl_FragCoord.xy),size),1);
  } else {
    // Bilinear by hand: the tracer's RGBA32F image need not be filterable.
    const vec2 p=uv*vec2(size)-.5,w=fract(p);
    const ivec2 i=ivec2(floor(p));
    outColor=vec4(mix(mix(colorAt(i,size),colorAt(i+ivec2(1,0),size),w.x),
                      mix(colorAt(i+ivec2(0,1),size),colorAt(i+ivec2(1,1),size),w.x),w.y),1);
  }
  outDepth=settings.miss;
  if((settings.flags&noDepth)!=0u)return;
  float device;
  if((settings.flags&depthInAlpha)!=0u) {
    device=texelFetch(sceneColor,min(ivec2(uv*vec2(size)),size-1),0).a;
  } else {
    const ivec2 depthSize=textureSize(sceneDepth,0);
    device=texelFetch(sceneDepth,min(ivec2(uv*vec2(depthSize)),depthSize-1),0).r;
  }
  // (Not below 1: nothing hit, or NaN.)
  if(!(device<1))return;
  const float w=settings.source.y/(device-settings.source.x);
  if(!(w>0)||isinf(w))return;
  outDepth=(settings.flags&viewDistance)!=0u ? min(w,settings.miss) : clamp(settings.target.x+settings.target.y/w,0,1);
}
