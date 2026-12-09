#version 450
// OpenXR eye resolve (runtime/xr_resolve.cpp, scene/stereo.h).
//
// The world was traced once, as a center view covering both eyes. Each eye
// pixel's own camera ray was traced too (pathtrace.comp XR_EYE_PASS): the
// surface the eye sees there, its material factor, its light in the radiance
// cache, and whether the center camera sees it (a ray from the center).
//
// - Seen by the center: the center's colour where the hit projects.
// - Not seen (a disocclusion: the eye sees around a nearer surface): the
//   center's colour per unit material factor at nearby pixels it does see,
//   at about the same distance, times the pixel's own factor: the traced
//   view's light (denoised, steady, tonemapped as around it), retextured.
//   Unseen sky takes the seen sky beside it.
// - Pixels within two of an occluder's edge or an unseen pixel are filled
//   too: the center's colour there blends in the occluder.
// - Without seen neighbours: the cache's light, mapped to the display by a
//   calibration counted where both see the surface; without that either, or
//   without the eye's rays (no path tracer or cache), the pixel's ray is
//   marched through the center's depth along its projection (the epipolar
//   line): the center's colour where it meets a surface the center saw, the
//   background beside an occluder it passes behind, the vanishing point for
//   the sky.
//
// The center image is the frame as shown on the desktop (gamma 2.2 encoded);
// the eye's swapchain image is sRGB, so the result is written linear.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#include "../../pathtrace/shaders/display.glsl"

layout(set = 0, binding = 0) uniform sampler2D centerColor; // bilinear
layout(set = 0, binding = 1) uniform sampler2D centerDepth; // nearest; the composite's depth attachment
layout(push_constant) uniform Eye {
  mat4 centerClipFromWorld; // the traced world camera (Vulkan Y)
  mat4 eyeWorldFromClip;    // inverse of the eye's camera (Vulkan Y)
  vec4 eyePosition;         // xyz world, w: nearest distance marched (units)
  vec4 extents;             // eye width, height, center width, height
  vec4 depth;               // the center's depth = x + y / w; z: relative tolerance; w: mode (2: tint fills)
  uvec4 trace;              // xy: the eye's traced pixels (0: none); zw: the calibration (0: none)
  uvec4 config;             // x: traced pixels per row; y: the calibration slot counted this frame
} eye;
// Per pixel four half pairs: the cache's light per unit of the surface's
// material factor (r, g), (b, t), then the factor (r, g), (b, seen: 1 where
// the center camera sees the hit, traced); t the hit
// distance along the pixel's ray, negative without the cache's light, 65504
// for the sky.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer EyeTexels { uvec4 data[]; };
// Two slots of the display's log2 ratio to the cache's light (fixed point,
// 1/64) and the pixels counted: the previous frame's is read, this frame's
// counted (cleared by the eye pass).
layout(buffer_reference, std430, buffer_reference_align = 4) buffer Calibration { int values[4]; };
const float kCalibrationScale = 64;
layout(location = 0) out vec4 result;

const int kSteps = 128;
const int kRefine = 6;

// The center's view depth (clip w) at a pixel; very large where nothing was drawn.
float centerW(vec2 uv) {
  float d = texture(centerDepth, uv).r;
  if (d >= 1.0 - 1e-6) return 1e30; // cleared: nothing drawn (sky)
  float denominator = d - eye.depth.x;
  if (abs(denominator) < 1e-7) return 1e30;
  float w = eye.depth.y / denominator;
  return w > 0 ? w : 1e30;
}

vec4 project(vec3 world) { return eye.centerClipFromWorld * vec4(world, 1); }

// The march: the center's colour (linear) along the ray; `fill`: a
// disocclusion's or occluded ray's (not a surface the center saw).
vec3 marched(vec3 origin, vec3 direction, out bool fill) {
  fill = false;

  // The ray's segment in the center's screen: from its nearest marched point
  // to (nearly) infinity, interpolated perspective-correctly in 1/w.
  float tNear = eye.eyePosition.w;
  vec4 h0 = project(origin + direction * tNear);
  for (int i = 0; i < 8 && h0.w < tNear * 0.25; ++i) {
    tNear *= 2;
    h0 = project(origin + direction * tNear);
  }
  vec4 h1 = project(origin + direction * 1e6 * max(tNear, 1));
  if (h1.w <= 0) {
    // Pointing away from the center camera (outside any sane view): black.
    return vec3(0);
  }
  vec2 s0 = h0.xy / h0.w, s1 = h1.xy / h1.w;
  float k0 = 1 / h0.w, k1 = 1 / h1.w;
  // The part of the segment inside the center image (Liang-Barsky).
  float aMin = 0, aMax = 1;
  vec2 d = s1 - s0;
  for (int axis = 0; axis < 2; ++axis) {
    if (abs(d[axis]) < 1e-9) {
      if (abs(s0[axis]) > 1) aMax = -1;
      continue;
    }
    float ta = (-1 - s0[axis]) / d[axis], tb = (1 - s0[axis]) / d[axis];
    aMin = max(aMin, min(ta, tb));
    aMax = min(aMax, max(ta, tb));
  }
  if (aMax <= aMin)
    return vec3(0);
  float lengthPixels = length(d * (aMax - aMin) * eye.extents.zw * 0.5);
  int steps = clamp(int(lengthPixels), 8, kSteps);

  float tolerance = eye.depth.z;
  // Each step from in front of the center's depth to behind it is refined to
  // where the ray crosses it. On a surface (the depth there lies between the
  // ray's depths on either side, within the tolerance) that is the hit. On a
  // depth step (an occluder's edge: the ray passed behind a nearer surface)
  // it is not, and the march goes on behind the occluder. A ray that comes
  // out from behind an occluder already past the farther surface (a
  // disocclusion) takes that surface's edge beside the occluder.
  float last = aMin;
  bool lastFront = false, lastBehind = false, hit = false, filled = false, occluded = false;
  float lastSurfaceW = 0, hitAt = aMax, best = aMax, bestScore = 1e30;
  for (int i = 0; i <= steps && !hit && !filled; ++i) {
    float a = mix(aMin, aMax, float(i) / float(steps));
    float rayW = 1 / mix(k0, k1, a);
    float surfaceW = centerW(mix(s0, s1, a) * 0.5 + 0.5);
    bool behindHere = rayW >= surfaceW;
    if (behindHere) {
      float score = (rayW - surfaceW) / surfaceW;
      if (score < bestScore) {
        bestScore = score;
        best = a;
      }
    }
    if (behindHere && lastFront) {
      // Where the ray crosses the depth between the two samples.
      float lo = last, hi = a;
      for (int r = 0; r < kRefine + 4; ++r) {
        float mid = (lo + hi) / 2;
        if (1 / mix(k0, k1, mid) >= centerW(mix(s0, s1, mid) * 0.5 + 0.5)) hi = mid;
        else lo = mid;
      }
      float before = 1 / mix(k0, k1, lo), after = 1 / mix(k0, k1, hi);
      float crossedW = centerW(mix(s0, s1, hi) * 0.5 + 0.5);
      if (crossedW >= before * (1 - tolerance) && crossedW <= after * (1 + tolerance)) {
        hit = true;
        hitAt = hi;
        break;
      }
      occluded = true; // passed behind an occluder's edge
    } else if (behindHere && lastBehind && surfaceW > lastSurfaceW * (1 + 4 * tolerance)) {
      // Out from behind an occluder onto a farther surface, already past it.
      float lo = last, hi = a, farW = surfaceW;
      for (int r = 0; r < kRefine + 4; ++r) {
        float mid = (lo + hi) / 2;
        if (centerW(mix(s0, s1, mid) * 0.5 + 0.5) >= farW * (1 - 4 * tolerance)) hi = mid;
        else lo = mid;
      }
      // A few pixels into the farther surface: the center's colour at an
      // edge blends in the occluder (antialiasing and upscaling spread it;
      // the depth doesn't), which would streak the fill with it.
      float pixelA = (aMax - aMin) / max(lengthPixels, 1.0);
      for (int r = 0; r < 4; ++r) {
        float further = min(hi + pixelA, aMax);
        if (centerW(mix(s0, s1, further) * 0.5 + 0.5) < farW * (1 - 4 * tolerance)) break;
        hi = further;
      }
      filled = true;
      hitAt = hi;
      break;
    } else if (behindHere) {
      occluded = true;
    }
    last = a;
    lastFront = !behindHere; // the sky too: a crossing from it is validated like any
    lastBehind = behindHere;
    lastSurfaceW = surfaceW;
  }
  float a = aMax; // nothing met: towards the vanishing point (sky)
  if (hit || filled)
    a = hitAt;
  else if (occluded)
    a = best;
  vec2 uv = clamp(mix(s0, s1, a) * 0.5 + 0.5, vec2(0), vec2(1));
  fill = !hit && (occluded || filled);
  return gammaDecodeSafe(texture(centerColor, uv).rgb, 2.2);
}

float luminance(vec3 c) { return dot(c, vec3(.2126, .7152, .0722)); }

// The center's colour (linear, bilinear) at the point at clip `c`, which the
// eye pass found the center camera sees (`seen`): inside its image, and not
// beside a nearer surface in its depth (an occluder's edge, where the
// center's colour blends in the occluder: antialiasing and upscaling spread
// it a pixel or two). Those pixels are filled like the disocclusion they
// border, or a thin line of the blend outlines it. The depth copy has its
// own size (the render's, before upscaling).
bool centerSees(vec4 c, bool seen, out vec3 color) {
  color = vec3(0);
  vec2 uv = c.xy / c.w * 0.5 + 0.5;
  if (!seen || !(c.w > 0) || any(lessThan(uv, vec2(0))) || any(greaterThan(uv, vec2(1))))
    return false;
  vec2 size = vec2(textureSize(centerDepth, 0));
  ivec2 base = ivec2(floor(uv * size - 0.5));
  for (int i = 0; i < 4; ++i) {
    ivec2 texel = clamp(base + ivec2(i & 1, i >> 1), ivec2(0), ivec2(size) - 1);
    float d = texelFetch(centerDepth, texel, 0).r;
    if (d >= 1.0 - 1e-6) continue;
    float denominator = d - eye.depth.x;
    if (abs(denominator) < 1e-7) continue;
    float w = eye.depth.y / denominator;
    if (w > 0 && w < c.w * (1 - 4 * eye.depth.z)) return false;
  }
  color = gammaDecodeSafe(texture(centerColor, uv).rgb, 2.2);
  return true;
}

// Beside a nearer surface in the eye's own image, or a pixel the center
// doesn't see (two pixels around): an occluder's edge or a fill's boundary,
// where the center's colour blends in the occluder (the depth copy may not
// hold it: a view model). Such pixels are filled, and not borrowed from.
bool occluderEdge(EyeTexels texels, ivec2 pixel, float distance) {
  for (int i = 0; i < 4; ++i) {
    ivec2 p = pixel + ivec2(i == 0 ? 2 : i == 1 ? -2 : 0, i == 2 ? 2 : i == 3 ? -2 : 0);
    if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, ivec2(eye.extents.xy)))) continue;
    uvec4 other = texels.data[uint(p.y) * eye.config.x + uint(p.x)];
    float near = abs(unpackHalf2x16(other.y).y);
    if (near < distance * (1 - 4 * eye.depth.z)) return true;
    // Beside a pixel the center doesn't see: the boundary of a fill, where
    // the center's colour is that beside the occluder's silhouette.
    if (unpackHalf2x16(other.w).y < .5) return true;
  }
  return false;
}

void main() {
  vec2 pixel = gl_FragCoord.xy;
  if (eye.depth.w > 2.5) {
    // Mode 3: the eye was rendered on its own (Forward+ stereo): its image,
    // as it is, at this pixel's place.
    result = vec4(max(gammaDecodeSafe(texture(centerColor, pixel / eye.extents.xy).rgb, 2.2), vec3(0)), 1);
    return;
  }
  vec2 ndc = pixel / eye.extents.xy * 2 - 1;
  vec4 onRay = eye.eyeWorldFromClip * vec4(ndc, 0.5, 1);
  vec3 origin = eye.eyePosition.xyz;
  vec3 direction = normalize(onRay.xyz / onRay.w - origin);

  vec3 color;
  int filledBy = 0; // 1 from neighbours or the cache, 2 the march
  float fillCeiling = 0;
  if (eye.trace.x != 0u || eye.trace.y != 0u) {
    EyeTexels texels = EyeTexels(eye.trace.xy);
    uvec4 texel = texels.data[uint(pixel.y) * eye.config.x + uint(pixel.x)];
    vec2 rg = unpackHalf2x16(texel.x), bt = unpackHalf2x16(texel.y);
    float t = bt.y;
    vec2 factorBSeen = unpackHalf2x16(texel.w);
    vec3 factor = vec3(unpackHalf2x16(texel.z), factorBSeen.x);
    bool seen = factorBSeen.y > .5;
    seen = seen && !occluderEdge(texels, ivec2(pixel), abs(t));
    vec3 light = vec3(rg, bt.x) * factor;
    if (t >= 65000.) {
      // The sky: the center's in this direction where it sees the sky there
      // (traced); else (beside a view model, say) that of the neighbouring
      // sky pixels it does see.
      vec4 far = project(origin + direction * 1e7);
      vec2 farUv = far.xy / far.w * .5 + .5;
      bool inside = far.w > 0 && all(greaterThanEqual(farUv, vec2(0))) && all(lessThanEqual(farUv, vec2(1)));
      if (seen && inside) {
        color = gammaDecodeSafe(texture(centerColor, farUv).rgb, 2.2);
      } else {
        vec3 skySum = vec3(0);
        float skyCount = 0, skyWeight = 0;
        float spin = fract(sin(dot(pixel, vec2(12.9898, 78.233))) * 43758.5453) * 6.2831853;
        // Discs of 3%, 8% and 20% of the width, the next only while too few
        // were found (the strip behind a near object can be wider).
        for (int k = 0; k < 72 && !(k > 0 && k % 24 == 0 && skyCount >= 4); ++k) {
          int i = k % 24;
          float radius = eye.extents.x * (k < 24 ? .03 : k < 48 ? .08 : .2);
          float r = radius * sqrt((float(i) + .5) / 24.);
          float a = float(i) * 2.39996323 + spin;
          ivec2 p = ivec2(pixel + r * vec2(cos(a), sin(a)));
          if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, ivec2(eye.extents.xy)))) continue;
          uvec4 other = texels.data[uint(p.y) * eye.config.x + uint(p.x)];
          if (unpackHalf2x16(other.y).y < 65000. || unpackHalf2x16(other.w).y < .5 ||
              occluderEdge(texels, p, 65504.))
            continue;
          vec4 otherOnRay = eye.eyeWorldFromClip * vec4((vec2(p) + .5) / eye.extents.xy * 2 - 1, 0.5, 1);
          vec4 otherFar = project(origin + normalize(otherOnRay.xyz / otherOnRay.w - origin) * 1e7);
          vec2 otherUv = otherFar.xy / otherFar.w * .5 + .5;
          if (!(otherFar.w > 0) || any(lessThan(otherUv, vec2(0))) || any(greaterThan(otherUv, vec2(1)))) continue;
          // The nearest dominate: the fill continues the sky beside it rather
          // than averaging a disc (a pale halo the occluder's shape).
          float near = 1 / (1 + r * r * .02);
          skySum += gammaDecodeSafe(texture(centerColor, otherUv).rgb, 2.2) * near;
          skyWeight += near;
          skyCount += 1;
        }
        if (skyCount > 0) {
          color = skySum / skyWeight;
          filledBy = 1;
        } else {
          bool fill;
          color = marched(origin, direction, fill);
          filledBy = fill ? 2 : 0;
        }
      }
    } else if (centerSees(project(origin + direction * abs(t)), seen, color)) {
      // Calibration: the display against the cache's light where both see
      // the surface, below the tonemapper's knee (linear there); a pixel in
      // 64, so the counts stay small.
      bool calibrating = (eye.trace.z != 0u || eye.trace.w != 0u) && t > 0 &&
                         (uint(pixel.x) & 7u) == 0u && (uint(pixel.y) & 7u) == 0u;
      float shown = luminance(color), cached = luminance(light);
      if (calibrating && shown > .002 && shown < .15 && cached > 1e-6) {
        int ratio = int(clamp(log2(shown / cached), -16., 16.) * kCalibrationScale);
        Calibration counts = Calibration(eye.trace.zw);
        atomicAdd(counts.values[eye.config.y * 2], ratio);
        atomicAdd(counts.values[eye.config.y * 2 + 1], 1);
      }
    } else {
      bool calibrated = false;
      float scale = 1;
      if (eye.trace.z != 0u || eye.trace.w != 0u) {
        Calibration counts = Calibration(eye.trace.zw);
        uint previous = eye.config.y ^ 1u;
        int sum = counts.values[previous * 2], samples = counts.values[previous * 2 + 1];
        calibrated = samples >= 64;
        scale = exp2(float(sum) / (kCalibrationScale * float(max(samples, 1))));
      }
      // Over the neighbours at about this distance (Vogel discs): the
      // display's colour per unit material factor where the center sees them
      // (the traced view's light: denoised, steady, exposed and tonemapped as
      // around the pixel), and the cache's light per unit factor (smoothing
      // its cells) for when none is seen. Either times the pixel's factor:
      // the texture kept.
      float distance = abs(t);
      vec3 sum = t > 0 ? vec3(rg, bt.x) : vec3(0);
      float weight = t > 0 ? 1 : 0, shownMax = 0;
      int shownCount = 0;
      vec3 transfer = vec3(0);
      float transferWeight = 0;
      float spin = fract(sin(dot(pixel, vec2(12.9898, 78.233))) * 43758.5453) * 6.2831853;
      // Discs of 3%, 8% and 20% of the width, the next only while too few
      // seen neighbours were found.
      for (int k = 0; k < 72 && !(k > 0 && k % 24 == 0 && shownCount >= 3); ++k) {
        int i = k % 24;
        float radius = eye.extents.x * (k < 24 ? .03 : k < 48 ? .08 : .2);
        float r = radius * sqrt((float(i) + .5) / 24.);
        float a = float(i) * 2.39996323 + spin;
        ivec2 p = ivec2(pixel + r * vec2(cos(a), sin(a)));
        if (any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, ivec2(eye.extents.xy)))) continue;
        uvec4 other = texels.data[uint(p.y) * eye.config.x + uint(p.x)];
        vec2 otherBt = unpackHalf2x16(other.y);
        float otherDistance = abs(otherBt.y);
        if (otherDistance >= 65000. || abs(otherDistance - distance) > .1 * distance) continue;
        bool otherCached = otherBt.y > 0;
        vec3 otherLight = vec3(unpackHalf2x16(other.x), otherBt.x);
        if (otherCached) {
          sum += otherLight;
          weight += 1;
        }
        vec4 otherOnRay = eye.eyeWorldFromClip * vec4((vec2(p) + .5) / eye.extents.xy * 2 - 1, 0.5, 1);
        vec3 otherDirection = normalize(otherOnRay.xyz / otherOnRay.w - origin);
        vec3 shown;
        vec2 otherBSeen = unpackHalf2x16(other.w);
        if (centerSees(project(origin + otherDirection * otherDistance),
                       otherBSeen.y > .5 && !occluderEdge(texels, p, otherDistance), shown)) {
          vec3 otherFactor = vec3(unpackHalf2x16(other.z), otherBSeen.x);
          shownMax = max(shownMax, luminance(shown));
          ++shownCount;
          float near = 1 / (1 + r * r * .02); // the nearest dominate
          transfer += shown / max(otherFactor, vec3(.05)) * near;
          transferWeight += near;
        }
      }
      // From three seen neighbours at least: from one or two in the dark,
      // single pixels flared (sparkles).
      if (shownCount > 0) fillCeiling = shownMax * 1.25 + 1e-3;
      if (shownCount >= 3) {
        color = transfer / transferWeight * factor;
        filledBy = 1;
      } else if (weight > 0 && calibrated) {
        color = prismToneMap(sum / weight * factor * scale, 1.0, false);
        filledBy = 1;
      } else {
        bool fill;
        color = marched(origin, direction, fill);
        filledBy = fill ? 2 : 0;
      }
    }
  } else {
    bool fill;
    color = marched(origin, direction, fill);
    filledBy = fill ? 2 : 0;
  }
  if (filledBy == 1 && fillCeiling > 0) {
    // No brighter than the brightest neighbour the center saw (and a little).
    float l = luminance(color);
    if (l > fillCeiling) color *= fillCeiling / l;
  }
  if (eye.depth.w > 1.5 && filledBy != 0)
    color = mix(color, filledBy == 1 ? vec3(1, 0, 1) : vec3(0, 1, 1), 0.5);
  result = vec4(max(color, vec3(0)), 1);
}
