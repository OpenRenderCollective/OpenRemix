#include "../../pathtrace/shaders/color.glsl"
layout(set = 1, binding = 0) uniform sampler2D albedoMap;
layout(set = 1, binding = 1) uniform sampler2D normalMap;
layout(set = 1, binding = 2) uniform sampler2D roughnessMap;
layout(set = 1, binding = 3) uniform sampler2D metallicMap;
layout(set = 1, binding = 4) uniform sampler2D emissionMap;
#include "material-common.glsl"
#include "../../pathtrace/shaders/hex_tiling.glsl"
// Hex tiling (remixapi_MaterialHexTilingEXT; docs/features/hex-tiling.md): the
// settings are remap[0].w's bits, 0 where a surface has none.
uint hexSettings(Material m) { return floatBitsToUint(m.remap[0].w); }
bool hexTiled(Material m) { return hexSettings(m) != 0u && (hexSettings(m) & hexNormalsAlone) == 0u; }
vec4 hexTexture(sampler2D map, uint settings, vec2 uv, vec2 dx, vec2 dy) {
  HexCells h = hexCells(settings, uv);
  vec4 sum = vec4(0);
  for (int i = 0; i < 3; ++i)
    if (h.weight[i] > 0) {
      HexCell c = hexCell(settings, h, uv, i);
      sum += h.weight[i] * textureGrad(map, c.uv, hexTurn(c.turn, dx), hexTurn(c.turn, dy));
    }
  return sum;
}
#define TILED_TEXTURE(map, m, uv) \
  (hexTiled(m) ? hexTexture(map, hexSettings(m), uv, dFdx(uv), dFdy(uv)) : texture(map, uv))
vec4 surfaceColor(Material m, vec4 albedo, vec4 vertexColor) {
  vec4 result = surfaceColorValues(m.state, m.factor, m.tint,
      decodeColorTexel(albedo, (m.maps.x & 32u) != 0u), vertexColor);
  result.rgb = clamp(result.rgb + m.pbrSurface.rgb, vec3(0), vec3(1));
  return result;
}
float surfaceAlpha(Material m, vec2 uv, float vertexAlpha) {
  uint op = FORWARD_ALPHA_OP(m.state.x);
  uint first = FORWARD_ALPHA_FIRST(m.state.x);
  uint second = FORWARD_ALPHA_SECOND(m.state.x);
  // Select-first and select-second ignore the other input.
  bool samplesAlbedo = (op != 2u && first == 1u) || (op != 1u && second == 1u);
  float texel = samplesAlbedo ? texture(albedoMap, uv).a : 1.0;
  vec4 a = argument(first, vec4(texel), vec4(vertexAlpha), vec4(m.factor.a));
  vec4 b = argument(second, vec4(texel), vec4(vertexAlpha), vec4(m.factor.a));
  return combine(op, a, b).a * m.tint.a;
}
void alphaTest(Material m, float alpha) {
  if (!alphaPass(m.state.y, uintBitsToFloat(m.state.z), alpha)) discard;
}
vec3 tangentNormal(vec3 local, vec2 uv, vec3 positionDx, vec3 positionDy, vec3 n, vec3 v) {
  vec2 tx = dFdx(uv), ty = dFdy(uv);
  float det = tx.x * ty.y - tx.y * ty.x;
  if (abs(det) < 1e-10 || dot(local, local) < 1e-10)
    return n;
  vec3 t = (positionDx * ty.y - positionDy * tx.y) / det;
  t -= n * dot(n, t);
  if (dot(t, t) < 1e-10)
    return n;
  t = normalize(t);
  vec3 b = cross(n, t);
  if (dot(b, (positionDy * tx.x - positionDx * ty.x) / det) < 0)
    b = -b;
  vec3 result = normalize(mat3(t, b, n) * vec3(local.xy, max(local.z, .001)));
  return dot(result, v) > 1e-4 ? result : n;
}
// A normal map's texel as a tangent-space direction.
vec3 decodedNormal(Material m, vec3 local) {
  if (m.maps.y == 4u)
    local =
        mat3(.81649658, 0, .57735027, -.40824829, .70710678, .57735027, -.40824829, -.70710678, .57735027) *
        local;
  else
    local = local * 2 - 1;
  if (m.maps.y == 1u) {
    local.xy = vec2(local.x + local.y, local.x - local.y) * .5;
    local.z = 1 - abs(local.x) - abs(local.y);
  }
  if ((m.maps.y == 2u) || (m.maps.y == 3u) || (m.pbr.z > 0))
    local.z = sqrt(max(0, 1 - dot(local.xy, local.xy)));
  if (m.maps.y == 3u)
    local.y = -local.y;
  return local;
}
// The normal map through hexagonal cells, each cell's normal turned back into
// the surface's tangent frame.
vec3 hexNormal(Material m, vec2 uv, vec2 dx, vec2 dy) {
  HexCells h = hexCells(hexSettings(m), uv);
  vec3 sum = vec3(0);
  for (int i = 0; i < 3; ++i)
    if (h.weight[i] > 0) {
      HexCell c = hexCell(hexSettings(m), h, uv, i);
      vec3 n = decodedNormal(m, textureGrad(normalMap, c.uv, hexTurn(c.turn, dx), hexTurn(c.turn, dy)).xyz);
      sum += h.weight[i] * vec3(hexTurnBack(c.turn, n.xy), n.z);
    }
  return sum;
}
vec3 mappedNormal(Material m, vec2 uv, vec3 positionDx, vec3 positionDy, vec3 n, vec3 v) {
  if ((m.maps.x & 4u) == 0u)
    return n;
  vec3 local = hexSettings(m) != 0u ? hexNormal(m, uv, dFdx(uv), dFdy(uv)) : decodedNormal(m, texture(normalMap, uv).xyz);
  local.xy *= m.pbrSurface.w;
  return tangentNormal(local, uv, positionDx, positionDy, n, v);
}
