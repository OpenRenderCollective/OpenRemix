// One layer of the water's normal map, its cells (hex tiling) moving with it.
vec3 waterLayer(Material m, vec2 uv) {
  vec2 dx = dFdx(uv), dy = dFdy(uv);
  uint settings = hexSettings(m);
  if (settings == 0u) return texture(normalMap, uv).xyz;
  HexCells h = hexCells(settings, uv);
  vec3 sum = vec3(0);
  for (int i = 0; i < 3; ++i)
    if (h.weight[i] > 0) {
      HexCell c = hexCell(settings, h, uv, i);
      vec3 n = textureGrad(normalMap, c.uv, hexTurn(c.turn, dx), hexTurn(c.turn, dy)).xyz - .5;
      sum += h.weight[i] * vec3(hexTurnBack(c.turn, n.xy), n.z);
    }
  // (Waves keep their height where cells mix: scene.glsl hexNormal.)
  return vec3(sum.xy / length(h.weight), sum.z) + .5;
}
vec3 waterNormal(Material m, WaterMaterial water, vec2 uv, vec3 positionDx, vec3 positionDy, vec3 n, vec3 v) {
  if (m.maps.y != 5u) return mappedNormal(m, uv, positionDx, positionDy, n, v);
  if ((m.maps.x & 4u) == 0u) return n;
  float seconds = water.optical.y;
  vec3 local = waterLayer(m, uv + water.scroll01.xy * seconds);
  if (water.optical.z > 1.5)
    local = (local + waterLayer(m, vec2(uv.x + uv.y, uv.y - uv.x) * .1 + water.scroll01.zw * seconds) +
             waterLayer(m, uv.yx * .45 + water.scroll2.xy * seconds)) / 3;
  local = local * 2 - 1;
  if (m.pbr.z > 0) local.z = sqrt(max(0, 1 - dot(local.xy, local.xy)));
  return tangentNormal(local, uv, positionDx, positionDy, n, v);
}
