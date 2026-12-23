layout(set=1,binding=0,std430) readonly buffer ExposureState { vec4 exposureState; } postState;
layout(set=1,binding=1) uniform sampler2D bloomImage;
// values: exposure, bloom blend, automatic exposure, contrast; lens: x the
// chromatic aberration (fraction of the width at its left and right edges);
// glare: the convolution bloom's blend, the display's UV scale on its image,
// threshold; glareSource: knee, limit, z > 0: its sky mask applies
// (postfx/convolution.h); flare: x the lens flares' intensity here, y theirs
// where they are added over the finished frame instead (lens_flare_over.frag).
layout(set=1,binding=2,std140) uniform PostSettings { vec4 values; vec4 lens; vec4 glare; vec4 glareSource; vec4 flare; } postSettings;
layout(set=1,binding=3) uniform sampler2D convolutionImage;
layout(set=1,binding=4) uniform sampler2D convolutionMask; // 0 on masked sky, which keeps its light
layout(set=1,binding=5) uniform sampler2D flareImage; // the lens flares' ghosts (postfx/lens_flare.h)
#include "glare.glsl"
// Lens chromatic aberration: where the red and blue channels of the pixel at
// `pixel` (of an image `size` pixels) are read, displaced outward and inward
// from the centre in proportion to the distance (none at the centre).
float lensAberration() { return postSettings.lens.x; }
void lensAberrationSamples(vec2 pixel,vec2 size,out vec2 red,out vec2 blue) {
  vec2 offset=(pixel-.5*size)*(2*postSettings.lens.x);
  red=pixel+offset;blue=pixel-offset;
}
// The convolution's spread light at `at` (its UV): Catmull-Rom bicubic
// from five bilinear taps (the four corner taps' weights are small and left
// out), so its grid's texels, a few display pixels each, do not show as
// bilinear diamonds. Clamped at zero, against the ringing past bright cores.
vec3 convolutionSpread(vec2 at) {
  vec2 size=vec2(textureSize(convolutionImage,0)),p=at*size,centre=floor(p-.5)+.5,f=p-centre;
  vec2 w0=f*(-.5+f*(1-.5*f)),w1=1+f*f*(-2.5+1.5*f),w2=f*(.5+f*(2-1.5*f)),w3=f*f*(-.5+.5*f);
  vec2 w12=w1+w2,t0=(centre-1)/size,t3=(centre+2)/size,t12=(centre+w2/w12)/size;
  vec3 sum=textureLod(convolutionImage,vec2(t12.x,t0.y),0).rgb*(w12.x*w0.y)+
           textureLod(convolutionImage,vec2(t0.x,t12.y),0).rgb*(w0.x*w12.y)+
           textureLod(convolutionImage,t12,0).rgb*(w12.x*w12.y)+
           textureLod(convolutionImage,vec2(t3.x,t12.y),0).rgb*(w3.x*w12.y)+
           textureLod(convolutionImage,vec2(t12.x,t3.y),0).rgb*(w12.x*w3.y);
  float weight=w12.x*w0.y+w0.x*w12.y+w12.x*w12.y+w3.x*w12.y+w12.x*w3.y;
  return max(sum/weight,vec3(0));
}
// The lens's ghosts at `uv`: light on top, a small fraction of what the lights send.
vec3 flareLight(float intensity,vec2 uv) {
  return intensity>0 ? intensity*min(textureLod(flareImage,uv,0).rgb,vec3(65504)) : vec3(0);
}
vec3 exposed(vec3 color) {
  float automatic=postSettings.values.z>0 ? postState.exposureState.x : 1;
  return color*(postSettings.values.x*automatic);
}
// Per-channel contrast around middle grey, before the tonemapper (w: the
// exponent; 0 off).
vec3 contrasted(vec3 color) {
  return postSettings.values.w>0 ? pow(max(color,vec3(0))/.18,vec3(postSettings.values.w))*.18 : color;
}
vec3 postColor(vec3 color, vec2 uv) {
  if(postSettings.values.y>0)
    color=mix(color,textureLod(bloomImage,uv,0).rgb,postSettings.values.y);
  // Convolution bloom: the blend of the pixel's spreading light leaves it, and
  // the kernel brings back what spread onto it from everywhere.
  if(postSettings.glare.x>0) {
    vec3 spread=convolutionSpread(uv*postSettings.glare.yz);
    float spreads=postSettings.glareSource.z>0 ? textureLod(convolutionMask,uv,0).x : 1.;
    color+=postSettings.glare.x*(spread-spreads*glareSource(color,postSettings.glare.w,postSettings.glareSource.x,
                                                            postSettings.glareSource.y));
  }
  return contrasted(exposed(color+flareLight(postSettings.flare.x,uv)));
}
