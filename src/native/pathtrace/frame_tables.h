#pragma once
// The per-frame tables of the path tracer (surface table, primary draws, TLAS
// inputs, SHARC and scene signature bytes, material descriptors, temporal
// staging), built from a TraceFrame and, when in use, the persistent static
// set. Vulkan-free: Env supplies the mesh views, so CPU tests can compare the
// persistent path against the rebuild path directly.
//
// Env requirements (duck-typed):
//   using View;        view.geometry->{input->address, accel->address, indexOffsets,
//                      groups[i].{surface, indices, triangleMap}, revision, fingerprint,
//                      diagonal}, view.vertices[s]->address, view.fingerprint,
//                      view.contentDigest
//   using VertexTable; scene::TemporalTable<shared_ptr<Buffer>> (value->address)
//   void resolveViews(const std::vector<Span> &instances, std::vector<const View *> &views);
//       the tracer's view lookup, conversions and uploads for these instances,
//       in order (Gpu::prepare's passes 0 and 1)
//   bool findViews(const std::vector<Span> &instances, std::vector<const View *> &views);
//       read-only: the current views, false when one needs work (validation)
//   std::shared_ptr<const void> owner(const View &view, uint32_t surface);
//       keeps a vertex buffer alive
//   [[noreturn]] void tooManyObjects();
// Optional:
//   static uint64_t shellAddress(const View &view, uint32_t surface, bool &eligible);
//       SCCR shell tracing (TraceSurface::shell): whether the surface's geometry
//       takes shell data, and its address (0 until built). Without it (Metal),
//       no surface has shell data.
#include "pathtrace/sharc_policy.h"
#include "pathtrace/material_optics.h"
#include "pathtrace/static_places.h"
#include "pathtrace/tlas_policy.h"
#include "platform/timing.h"
#include "platform/workers.h"
#include "scene/static_scene.h"
#include "scene/temporal.h"
#include "scene/trace_frame.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace remix::trace::detail {
  // Its normal map flows (remixapi_MaterialNormalFlowEXT; flowFields).
  inline bool flows(const scene::Material &material) {
    return material.normalFlow && material.normalTexture && material.normalEncoding == 5 &&
           material.subsurface.weight <= 0;
  }
  inline bool hasScrollingNormals(const scene::Material &material) {
    if (!material.normalTexture || material.normalEncoding != 5)
      return false;
    if (flows(material))
      return material.normalFlow->rate != 0;
    const unsigned count = material.scrollLayers == 3 ? 6 : 2;
    return std::any_of(material.scroll, material.scroll + count, [](float rate) { return rate != 0; });
  }
  inline bool hasScrollingTint(const scene::Material &material) {
    return material.texture && scene::measuredSheet(material).has_value() &&
           (material.transmittanceScroll[0] != 0 || material.transmittanceScroll[1] != 0);
  }
  struct TraceSurface {
    uint64_t vertices = 0, indices = 0;
    float tint[4] = {}, uv[4] = {}, factor[4] = {};
    // textureState: albedo, wound record (woundFields: its surface table
    // index; 0 none), emission + 1, texture motion (half2, textureMotion).
    uint32_t state[4] = {}, textureState[4] = {};
    uint64_t triangleMap = 0, traceIndices = 0;
    uint64_t previousVertices = 0, debugIdentity = 0;
    scene::Matrix previousModel{};
    float emission[4] = {};
    float pbr[4] = {};            // perceptual roughness, metalness, enabled; translucent body or metal colour
    uint32_t pbrTextures[4] = {}; // roughness, metalness, normal; index + 1
    uint32_t material[4] = {};    // scene::MaterialDecode: flags; the rest unused
    float film[4] = {};           // iridescence (filmFields): strength (0: none), film index, thickness nm, structural
    uint32_t filmMaps[4] = {};    // half2(min, max nm), half2(flow amplitude, scale), flow speed, map + 1 | alpha << 31
                                  // (or a gradient map's: gradientFields)
    // subsurfaceFields: scattering radius in metres per channel, weight (0:
    // none); transmittance, anisotropy; single scattering albedo, measurement
    // distance (a profile's: its largest sample radius in metres); the maps' + 1
    // (transmittance, thickness, radius or single scattering albedo), the kind.
    float subsurface[4] = {}, subsurfaceColor[4] = {}, subsurfaceThin[4] = {};
    uint32_t subsurfaceMaps[4] = {};
    // A gradient map's burn (gradientFields; 0 none); the rest unused.
    uint32_t gradient[4] = {};
    // Post-evaluation PBR adjustments (Material PBR editor / overrides):
    // pbrScaleBias: roughnessScale, roughnessBias, metallicScale, metallicBias
    // pbrSurface:   albedoBias (r, g, b), normalStrength
    float pbrScaleBias[4] = {1.f, 0.f, 1.f, 0.f};
    float pbrSurface[4] = {0.f, 0.f, 0.f, 1.f};
    // SCCR displacement (reliefFields): the relief field's slot + 1 (bits
    // 0-15) | cones in G (bit 16) | shell eligible (bit 17), float bits of
    // displace in and out; the shell data's address (0: none).
    uint32_t relief[4] = {};
    uint64_t shell = 0, shellReserved = 0;
    // The draw's object-to-world transform this frame: SCCR self-shadows and
    // shell marches rebuild a displaced pixel's triangle from its G-buffer
    // record (surface, triangle) in world space.
    scene::Matrix model{};
    // remixapi_MaterialOpenPbrEXT (layerFields; all zero without it).
    uint32_t layers[20] = {};
  };
  static_assert(sizeof(TraceSurface) == 576 && offsetof(TraceSurface, relief) == 400 &&
                offsetof(TraceSurface, shell) == 416 && offsetof(TraceSurface, model) == 432 &&
                offsetof(TraceSurface, layers) == 496);
  // IEEE binary16 bits of v, rounded to nearest (subnormals kept).
  inline uint32_t halfBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, 4);
    const uint32_t sign = bits >> 16 & 0x8000u;
    const float a = std::min(std::fabs(v), 65504.f);
    if (a < 6.1035156e-5f)
      return sign | uint32_t(std::lround(a / 5.9604645e-8f));
    std::memcpy(&bits, &a, 4);
    bits += 0x1000u; // round
    return sign | (((bits >> 23) - 112) << 10) | (bits >> 13 & 0x3ffu);
  }
  // SCCR displacement's material fields (TraceSurface::relief) without the
  // relief field's slot: cones in G (bit 16), then the depths' float bits.
  // Zero for a material that is not displaced (scene::displacedMaterial).
  inline void reliefFields(const scene::Material &material, uint32_t relief[4]) {
    std::fill_n(relief, 4, 0u);
    if (!scene::displacedMaterial(material))
      return;
    relief[0] = material.reliefCones ? 1u << 16 : 0u;
    std::memcpy(&relief[1], &material.displaceIn, 4);
    std::memcpy(&relief[2], &material.displaceOut, 4);
  }
  // The material-only fields of a surface. A remapped map's bias takes its
  // constant's place in pbr (unused beside a map) and its scale material[1 +
  // map]; material[3] holds per map (bits 8 x map) channel, invert << 2, curve
  // << 3 and remapped << 7, and the exponent in 1/16 (bits 16 + 8 x map).
  // Water (normal encoding 5, no such maps) has its scroll rates there
  // instead, as half floats: base, layer 1 and layer 2 in material[1..3].
  // maps[3]: the normal decoding (scene.glsl materialNormal).
  inline void materialFields(const scene::Material &material, float pbr[4], uint32_t decodeOut[4], uint32_t &normal) {
    pbr[0] = material.roughness;
    pbr[1] = material.metallic;
    pbr[2] = material.pbr ? 1.f : 0.f;
    const auto decode = scene::materialDecode(material);
    decodeOut[0] = decode.flags & ~(material.transmission && material.transmittanceDistance > 0
                                        ? scene::MaterialDecode::metalColor | scene::MaterialDecode::pbrBlur
                                        : 0u);
    if (material.thinWallThickness > 0 && scene::validSmoothBoundary(material))
      decodeOut[0] |= measuredSheetMaterialFlag;
    // A translucent body: its refractive index and measurement distance, half
    // floats in pbr[3] (scene.glsl thickSheet); zero for everything else.
    if (material.transmission && material.transmittanceDistance > 0 && material.thinWallThickness == 0) {
      // A fog body (remixapi_MaterialTranslucentFogEXT): its fog end, negated
      // (scene.glsl bodyTransmittance).
      const float distance = std::min(material.transmittanceDistance, 65504.f);
      const uint32_t packed =
          detail::halfBits(material.refractiveIndex) | detail::halfBits(material.fogBody ? -distance : distance) << 16;
      std::memcpy(&pbr[3], &packed, 4);
    } else if (decode.flags & (scene::MaterialDecode::metalColor | scene::MaterialDecode::pbrBlur)) {
      // An opaque material's metal colour (unorm8 RGB) and roughness map blur
      // (1/16 mips, high byte): scene.glsl materialMetal, materialParameters.
      std::memcpy(&pbr[3], &decode.pbrWord, 4);
    }
    const std::shared_ptr<scene::Texture> *textures[] = {&material.roughnessTexture, &material.metallicTexture};
    for (unsigned i = 0; i < 2; ++i) {
      const auto &r = material.remap[i];
      if (!*textures[i] || r.identity())
        continue;
      pbr[i] = r.bias;
      std::memcpy(&decodeOut[1 + i], &r.scale, sizeof(float));
      const uint32_t bits = r.channel | uint32_t(r.invert) << 2 | uint32_t(r.curve) << 3 | 128u;
      const uint32_t exponent = uint32_t(std::lround(std::clamp(r.exponent, 0.f, 15.9375f) * 16));
      decodeOut[3] |= bits << (8 * i) | exponent << (16 + 8 * i);
    }
    if (material.normalEncoding == 5) {
      for (unsigned i = 0; i < 3; ++i)
        decodeOut[1 + i] = detail::halfBits(material.scroll[2 * i]) | detail::halfBits(material.scroll[2 * i + 1])
                                                                          << 16;
      // Two-channel maps (BC5) reconstruct Z here too (bit 0), as other encodings do:
      // without it Z read 0 and the water's normals lay flat along its surface.
      const uint32_t water = flows(material) ? 80 : material.scrollLayers == 3 ? 48 : 16;
      normal = water |
               uint32_t(material.normalTexture && material.normalTexture->pixels.twoChannel);
      return;
    }
    normal = material.normalEncoding == 1 ? 2
             : material.normalEncoding == 4
                 ? 8
                 : (material.normalEncoding == 3 ? 4 : 0) |
                       uint32_t(material.normalTexture && material.normalTexture->pixels.twoChannel);
  }
  // remixapi_MaterialOpenPbrEXT (scene::Material::openPbr) as the shaders
  // read it (scene.glsl surfaceLayers), unorm8 unless noted:
  //   [0] specular colour RGB | 1 << 24 (enabled)
  //   [1] half2(the dielectric base's reflectance at normal incidence,
  //       specular weight): by the specular index (relative to the coat's
  //       under one), times the weight
  //   [2] coat weight | coat roughness << 8 | a quarter of the coat's
  //       reflectance at normal incidence << 16 | diffuse roughness << 24
  //   [3] coat colour RGB | coat darkening << 24
  //   [4] fuzz colour RGB | fuzz weight << 24
  //   [5] fuzz roughness | base weight << 8 | anisotropy << 16 | coat anisotropy << 24
  //   [6] half2(coat index, specular index)
  //   [7] the weight map's slot + 1 | the tint map's << 16 (the maps' slots: set by assign)
  //   [8] the specular map's | the coat map's << 16
  //   [9] the roughness map's | the coat normal map's << 16
  //   [10] the tangent map's | the tangent's rotation (unorm16, turns) << 16
  //   [15] the coat tangent map's | the coat tangent's rotation (unorm16, turns) << 16
  //   [16] the index map's | the transmission map's << 16; [17] the scatter map's
  // On a translucent material (an OpenPBR glass; pathtrace.comp glassWeight on):
  //   [11] transmission weight | 1 << 9 (a glass)
  //   [12] the base's colour RGB (the share that does not transmit)
  //   [13] the body's scattering over the measurement distance RGB | its anisotropy (unorm of g / 2 + .5) << 24
  //   [14] the index's spread by wavelength << 16 (a half: the dispersion's scale times (index - 1) over the
  //        Abbe number)
  inline void layerFields(const scene::Material &material, uint32_t layers[20]) {
    std::fill_n(layers, 20, 0u);
    const auto &p = material.openPbr;
    if (!p.enabled)
      return;
    const auto unorm = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 255)); };
    const auto rgb = [&](const float c[3]) { return unorm(c[0]) | unorm(c[1]) << 8 | unorm(c[2]) << 16; };
    const auto f0 = [](float eta) { return (eta - 1) * (eta - 1) / ((eta + 1) * (eta + 1)); };
    // (A glass's index is its translucent material's.)
    const float ior = material.transmission ? std::clamp(material.refractiveIndex, 1.f, 3.f) : p.specularIor;
    const float eta = ior + (ior / p.coatIor - ior) * p.coatWeight;
    layers[0] = rgb(p.specularColor) | 1u << 24;
    layers[1] = halfBits(std::min(p.specularWeight * f0(eta), .99999f)) | halfBits(p.specularWeight) << 16;
    layers[2] = unorm(p.coatWeight) | unorm(p.coatRoughness) << 8 | unorm(4 * f0(p.coatIor)) << 16 |
                unorm(p.diffuseRoughness) << 24;
    layers[3] = rgb(p.coatColor) | unorm(p.coatDarkening) << 24;
    layers[4] = rgb(p.fuzzColor) | unorm(p.fuzzWeight) << 24;
    layers[5] = unorm(p.fuzzRoughness) | unorm(p.baseWeight) << 8 | unorm(p.anisotropy) << 16 |
                unorm(p.coatAnisotropy) << 24;
    layers[6] = halfBits(p.coatIor) | halfBits(ior) << 16;
    if (material.transmission) {
      // A glass: the share that transmits, the base's colour (of the share that does not), and for a body
      // (a measurement distance) its scattering over that distance and its index's spread by wavelength.
      // The hit works the body's colours out of these and its transmission colour (pathtrace.comp surfaceHit).
      const bool body = material.transmittanceDistance > 0 && !material.fogBody;
      layers[11] = unorm(p.transmissionWeight) | 1u << 9;
      layers[12] = rgb(p.baseColor);
      const float none[3] = {};
      layers[13] = rgb(body ? p.scatter : none) | unorm(p.scatterAnisotropy * .5f + .5f) << 24;
      const float spread = body ? p.dispersionScale * (ior - 1) / std::max(p.dispersionAbbe, 1e-3f) : 0.f;
      layers[14] = halfBits(spread) << 16;
    }
    layers[15] = uint32_t(std::lround((p.coatTangentRotation - std::floor(p.coatTangentRotation)) * 65535)) << 16;
    layers[10] = uint32_t(std::lround((p.tangentRotation - std::floor(p.tangentRotation)) * 65535)) << 16;
  }
  // A material's thin film (scene::Material::iridescence), but for its
  // thickness map's descriptor (filmMaps[3] bits 0-30, set by assign).
  inline void filmFields(const scene::Material &material, float film[4], uint32_t maps[4]) {
    const auto &f = material.iridescence;
    if (f.strength <= 0)
      return;
    film[0] = f.strength;
    film[1] = f.ior;
    film[2] = f.thickness;
    film[3] = f.structural;
    maps[0] = halfBits(f.min) | halfBits(f.max) << 16;
    maps[1] = halfBits(f.flowAmplitude) | halfBits(f.flowScale) << 16;
    std::memcpy(&maps[2], &f.flowSpeed, 4);
    maps[3] = f.fromAlpha ? 1u << 31 : 0;
  }
  // remixapi_MaterialGradientMapEXT (MaterialDecode::gradientMap) in the
  // film's fields, which such a material lacks (film[0] stays 0): film[1]
  // half2(skin row, cloth row), film[2] half2(blood range), film[3] the blood
  // colour as unorm8 RGB; maps[0] the gradient's texture slot | (the
  // detail's + 1) << 16, maps[1..3] half2 sprite offset, detail U, detail V;
  // burnOut (the surface's gradient[0]) the burn texture's slot + 1 |
  // the half burn strength << 16, 0 without a burn or at strength 0, where
  // the burn step changes nothing (scene.glsl gradientAlbedo).
  inline void gradientFields(const scene::GradientMap &g, uint32_t gradient, uint32_t detail, uint32_t burn,
                             float film[4], uint32_t maps[4], uint32_t &burnOut) {
    uint32_t color = 0;
    for (unsigned i = 0; i < 3; ++i)
      color |= uint32_t(std::lround(std::clamp(g.bloodColor[i], 0.f, 1.f) * 255)) << (8 * i);
    const uint32_t words[3] = {halfBits(g.skinRow) | halfBits(g.clothRow) << 16,
                               halfBits(g.bloodRange[0]) | halfBits(g.bloodRange[1]) << 16, color};
    film[0] = 0;
    std::memcpy(&film[1], words, sizeof(words));
    maps[0] = gradient | detail << 16;
    maps[1] = halfBits(g.spriteOffset[0]) | halfBits(g.spriteOffset[1]) << 16;
    maps[2] = halfBits(g.detailU[0]) | halfBits(g.detailU[1]) << 16;
    maps[3] = halfBits(g.detailV[0]) | halfBits(g.detailV[1]) << 16;
    const uint32_t strength = halfBits(std::clamp(g.burnStrength, 0.f, 1.f));
    burnOut = burn && strength ? burn | strength << 16 : 0;
  }
  // remixapi_MaterialPortalRimEXT (MaterialDecode::portalRim) in the film's
  // fields, which such a material lacks (film[0] stays 0): film[1] the colour
  // scale; maps[0] the ramp's texture slot. The noise is the albedo texture
  // (scene.glsl portalRim).
  inline void portalRimFields(const scene::PortalRim &rim, uint32_t ramp, float film[4], uint32_t maps[4]) {
    film[0] = 0;
    film[1] = rim.colorScale;
    film[2] = film[3] = 0;
    maps[0] = ramp;
    maps[1] = maps[2] = maps[3] = 0;
  }
  // remixapi_MaterialBlendModulationEXT (MaterialDecode::blendModulation) in
  // the film's fields, which such a material lacks (film[0] stays 0): film[1..3]
  // the transform's u row, maps[1..3] its v row (float bits), maps[0] the
  // mask's texture slot (scene.glsl blendModulated).
  inline void blendModulationFields(const scene::BlendModulation &b, uint32_t mask, float film[4], uint32_t maps[4]) {
    film[0] = 0;
    std::copy_n(b.transform[0], 3, film + 1);
    std::memcpy(maps + 1, b.transform[1], 3 * sizeof(float));
    maps[0] = mask;
  }
  // remixapi_MaterialColorModulationEXT (MaterialDecode::colorModulation) in
  // the film's fields, which such a material lacks (film[0] stays 0), as half
  // floats: film[1] the u row's coefficients, film[2] the two offsets,
  // film[3] the v row's coefficients; maps[0] the texture's slot, maps[1] the
  // scroll (scene.glsl colorModulation).
  inline void colorModulationFields(const scene::ColorModulation &c, uint32_t slot, float film[4], uint32_t maps[4]) {
    auto pair = [](float a, float b) { return halfBits(a) | halfBits(b) << 16; };
    const uint32_t words[3] = {pair(c.transform[0][0], c.transform[0][1]), pair(c.transform[0][2], c.transform[1][2]),
                               pair(c.transform[1][0], c.transform[1][1])};
    film[0] = 0;
    std::memcpy(&film[1], words, sizeof(words));
    maps[0] = slot;
    maps[1] = pair(c.scroll[0], c.scroll[1]);
    maps[2] = maps[3] = 0;
  }
  // Both modulations (the second texture's alpha the coverage the blend
  // shapes; no scroll): colorModulationFields, then maps[0] the second
  // texture's slot | the mask's << 16 and maps[1..3] the mask's transform as
  // half floats, packed as the second texture's (scene.glsl blendModulation).
  inline void layerModulationFields(const scene::ColorModulation &c, uint32_t slot, const scene::BlendModulation &b,
                                    uint32_t mask, float film[4], uint32_t maps[4]) {
    colorModulationFields(c, slot, film, maps);
    auto pair = [](float x, float y) { return halfBits(x) | halfBits(y) << 16; };
    maps[0] = slot | mask << 16;
    maps[1] = pair(b.transform[0][0], b.transform[0][1]);
    maps[2] = pair(b.transform[0][2], b.transform[1][2]);
    maps[3] = pair(b.transform[1][0], b.transform[1][1]);
  }
  // remixapi_MaterialSolidEnergyEXT (MaterialDecode::solidEnergy) in the
  // film's fields, which such a material lacks (film[0] stays 0), as half
  // floats: film[1] the intensity and the sway's period, film[2] the base's
  // scroll, film[3] detail 1's; maps[0] and maps[1] the details' texture
  // slots, maps[2] detail 2's scroll, maps[3] the sway's amplitude
  // (scene.glsl solidEnergy).
  inline void solidEnergyFields(const scene::SolidEnergy &e, uint32_t detail1, uint32_t detail2, float film[4],
                                uint32_t maps[4]) {
    auto pair = [](float a, float b) { return halfBits(a) | halfBits(b) << 16; };
    const uint32_t words[3] = {pair(e.intensity, e.detail1Sway[1]), pair(e.baseScroll[0], e.baseScroll[1]),
                               pair(e.detail1Scroll[0], e.detail1Scroll[1])};
    film[0] = 0;
    std::memcpy(&film[1], words, sizeof(words));
    maps[0] = detail1;
    maps[1] = detail2;
    maps[2] = pair(e.detail2Scroll[0], e.detail2Scroll[1]);
    maps[3] = pair(e.detail1Sway[0], 0);
  }
  // remixapi_InstanceInfoWoundCutEXT: a surface's wound record, an entry of
  // the surface table after the frame's surfaces that no instance points to
  // (the surface's textureState[1] does; vertex-wound.comp). Its fields
  // hold: previousVertices the bind pose (the surface's vertices as
  // submitted, in the shading vertex layout; 0: not uploaded, uncut); tint,
  // uv, factor the first ellipsoid's rows (axis, -axis . center), emission,
  // pbr, film the second's; previousModel's columns the projection scale and
  // bias and each half's cut scale-bias; state[0..2] the float bits of the
  // mapping scale, second blend and threshold; textureState the cut
  // texture's slot, 0, the vertex count and the first of the surface's
  // vertices in the frame's wound vertices (vertex-wound.comp evaluates each
  // vertex there once a frame; scene.glsl woundAt interpolates them).
  inline TraceSurface woundFields(const scene::WoundCut &w, uint64_t bindPose, uint32_t cut, uint32_t vertices,
                                  uint32_t firstVertex) {
    TraceSurface r;
    r.previousVertices = bindPose;
    float *rows[2][3] = {{r.tint, r.uv, r.factor}, {r.emission, r.pbr, r.film}};
    for (unsigned e = 0; e < 2; ++e)
      for (unsigned axis = 0; axis < 3; ++axis) {
        const float *a = w.ellipsoids[e][1 + axis], *c = w.ellipsoids[e][0];
        std::copy_n(a, 3, rows[e][axis]);
        rows[e][axis][3] = -(a[0] * c[0] + a[1] * c[1] + a[2] * c[2]);
      }
    std::copy_n(w.projectionScale, 4, r.previousModel.data());
    std::copy_n(w.projectionBias, 4, r.previousModel.data() + 4);
    std::copy_n(w.cutScaleBias[0], 4, r.previousModel.data() + 8);
    std::copy_n(w.cutScaleBias[1], 4, r.previousModel.data() + 12);
    const float scalars[3] = {w.mappingScale, w.secondBlend, w.threshold};
    std::memcpy(r.state, scalars, sizeof(scalars));
    r.textureState[0] = cut;
    r.textureState[2] = vertices;
    r.textureState[3] = firstVertex;
    return r;
  }
  // A surface's bind pose for its wound record: the shading vertices of an
  // unskinned surface, else the bind pose a skinned view uploaded
  // (MeshView::skinSource of this mesh; 0 until it has).
  template <class View> uint64_t bindPose(const View &view, const scene::Draw &draw) {
    if (!draw.surface->bonesPerVertex || !draw.bones)
      return view.vertices.at(draw.surfaceIndex)->address;
    if constexpr (requires {
                    view.skinSource;
                    view.skinMesh;
                  }) {
      if (draw.surfaceIndex < view.skinSource.size() && view.skinSource[draw.surfaceIndex] &&
          !view.skinMesh.owner_before(draw.mesh) && !draw.mesh.owner_before(view.skinMesh) && !view.skinMesh.expired())
        return view.skinSource[draw.surfaceIndex]->address;
    }
    return 0;
  }
  // A material's subsurface scattering (scene::Material::subsurface), but for
  // its maps' descriptors (assign). A profile's radius is RTX Remix's (world
  // units of 1 cm, its SSS_METERS_UNIT, whatever the scene's scale).
  inline void subsurfaceFields(const scene::Material &material, float out[4], float color[4], float thin[4],
                               uint32_t maps[4]) {
    const auto &s = material.subsurface;
    if (s.weight <= 0)
      return;
    std::copy_n(s.transmittance, 3, color);
    color[3] = s.anisotropy;
    if (s.diffusionProfile) {
      for (unsigned c = 0; c < 3; ++c)
        out[c] = s.radius[c] * s.radiusScale * 1e-4f;
      thin[3] = s.maxSampleRadius;
      maps[3] = 1;
    } else {
      std::copy_n(s.singleScatteringAlbedo, 3, thin);
      thin[3] = s.measurementDistance;
      maps[3] = 2;
    }
    out[3] = s.weight;
  }
  // remixapi_MaterialNormalFlowEXT (normal decoding bit 64) in the subsurface
  // fields, which water lacks (their weight stays 0): the flow map's u row and
  // the strength, its v row and the distance; maps[2] half2(noise scale,
  // rate). maps[0] and [1]: the flow and noise maps' slots + 1, set by assign.
  inline void flowFields(const scene::NormalFlow &f, float color[4], float thin[4], uint32_t maps[4]) {
    std::copy_n(f.transform[0], 3, color);
    color[3] = f.strength;
    std::copy_n(f.transform[1], 3, thin);
    thin[3] = f.distance;
    maps[2] = halfBits(f.noiseScale) | halfBits(f.rate) << 16;
  }
  // A surface's texture motion since the committed frame, for motion vectors
  // that follow a scrolling texture (remixapi_InstanceInfoTexcoordTransformEXT):
  // the mesh UVs at which last frame showed the texel now at a point are its
  // UVs plus this (half2; scene.glsl textureShift). A still camera otherwise
  // tells Ray Reconstruction the texture did not move, and its history blurs
  // it along the scroll. Whole repeats (a wrapped offset) are not motion;
  // sprite cells and scale changes are left without.
  inline uint32_t textureMotion(const scene::Draw &draw, const std::array<float, 4> &uv,
                                const scene::TemporalHistory::SurfaceHistory &previous) {
    if (!draw.texcoordMoves() && !previous.draw.texcoordMoves())
      return 0;
    if (uint32_t(draw.material->rows) * draw.material->columns > 1 || uv[0] != previous.uv[0] ||
        uv[1] != previous.uv[1] || uv[0] == 0 || uv[1] == 0)
      return 0;
    uint32_t packed = 0;
    for (unsigned axis = 0; axis < 2; ++axis) {
      float shift = uv[axis + 2] - previous.uv[axis + 2];
      shift -= std::round(shift);
      packed |= halfBits(shift / uv[axis]) << (16 * axis);
    }
    return packed;
  }
  // A display-encoded value (gamma 2.2) to linear.
  inline float linear(float c) { return std::pow(c, 2.2f); }
  // Decal paint mode (TraceSurface state bits 7-8): 0 alpha-over, 1 multiply
  // (DST_COLOR*ZERO or ZERO*SRC_COLOR), 2 double multiply (DST_COLOR*SRC_COLOR, mod2x).
  inline uint32_t decalMode(const scene::Blend &b) {
    constexpr uint32_t zero = 0, srcColor = 2, dstColor = 4;
    if (b.op != 0)
      return 0;
    if (b.src == dstColor && b.dst == srcColor)
      return 2;
    if ((b.src == dstColor && b.dst == zero) || (b.src == zero && b.dst == srcColor))
      return 1;
    return 0;
  }
  // Additive blending (TraceSurface state.x bits 14-15; scene.glsl
  // additiveSurface; Draw::additive): a blended layer added over what is
  // behind it, the destination factor ONE and the source ONE or (bit 15)
  // SRC_ALPHA. It is traced as light, not matter: it passes every ray and
  // emits its colour.
  inline uint32_t additiveBits(const scene::Draw &draw) {
    const uint32_t additive = draw.additive();
    return additive ? 1u << 14 | uint32_t(additive == 2) << 15 : 0u;
  }
} // namespace remix::trace::detail

namespace remix::trace {
  using detail::TraceSurface;
  struct PrimaryDraw {
    scene::Matrix model;
    uint32_t surfaceIndex = 0, count = 0;
    bool blended = false;
    bool viewModel = false;      // drawn after the scene, in front of it (recordPrimary)
    bool reflectionOnly = false; // not in the G-buffer (Draw::reflectionOnly)
    uint8_t backdrop = 0;        // remixapi_InstanceInfoBackdropEXT role (recordPrimary)
    // Object-space bounds of the instance's geometry, for the G-buffer's
    // frustum culling; `bounded` is false for geometry that deforms.
    bool bounded = false;
    float low[3] = {}, high[3] = {};
    // gbuffer.frag discards none of its fragments (no alpha test or blending,
    // CUT group, wound, camera culling or backdrop role; back faces are
    // gbuffer.vert's): the G-buffer tests their depth before shading them.
    bool solid = false;
  };
  // Per-material surface fields; the texture slots are frame indices.
  struct MaterialSlots {
    uint32_t albedo = 0, emissive = 0, burn = 0; // burn: gradient[0] (gradientFields)
    float pbr[4] = {}, emission[4] = {};
    uint32_t decode[4] = {}, maps[4] = {};
    SheetMaterial sheet;
    float film[4] = {};
    uint32_t filmMaps[4] = {};
    float subsurface[4] = {}, subsurfaceColor[4] = {}, subsurfaceThin[4] = {};
    uint32_t subsurfaceMaps[4] = {};
    float pbrScaleBias[4] = {1.f, 0.f, 1.f, 0.f};
    float pbrSurface[4] = {0.f, 0.f, 0.f, 1.f};
    uint32_t relief[4] = {}; // TraceSurface::relief
    uint32_t layers[20] = {}; // TraceSurface::layers
  };
  // One entry of the frame's texture descriptor array, in first-use order:
  // Albedo (sampledMaterial), Map (sampledTexture of *texture) or Emission.
  struct DescriptorRequest {
    enum Kind : uint8_t { Albedo, Map, Emission };
    std::shared_ptr<scene::Material> material;
    const std::shared_ptr<scene::Texture> *texture = nullptr;
    Kind kind = Albedo;
    bool operator==(const DescriptorRequest &other) const {
      return material == other.material && kind == other.kind &&
             (kind != Map || texture->get() == other.texture->get());
    }
  };
  // Byte layouts of the SHARC geometry and scene signatures.
  constexpr size_t staticInstanceBytes = 8 + 4 + sizeof(scene::Matrix) + sizeof(uintptr_t) + 8 + 8;
  constexpr size_t staticSurfaceBytes =
      4 * 4 * 4 + 2 * 4 * 4 + sizeof(TraceSurface::layers) + sizeof(SheetMaterial);
  constexpr size_t dynamicInstanceBytes = 8 + 4 + sizeof(scene::Matrix) + 8 + 8;
  constexpr size_t sceneInstanceBytes = sizeof(scene::Matrix) + 8 + 8 + 4 + 4;
  constexpr size_t sceneSurfaceBytes = offsetof(TraceSurface, previousVertices);

  // A frame's scene signature: the bytes compared against the previous frame
  // to detect change, kept as segments so an unchanged static prefix is not
  // copied or compared. equal() is exactly the comparison of the
  // concatenated bytes.
  struct SceneSignature {
    struct Segment {
      const uint8_t *data = nullptr;
      size_t count = 0, stride = 0, width = 0; // count records of width bytes, stride apart
      size_t bytes() const { return count * width; }
    };
    std::vector<uint8_t> head, tailInstances, tailMaterials, tailSurfaces, frame;
    std::shared_ptr<const void> prefix; // keeps the prefix segments alive
    Segment prefixInstances, prefixMaterials, prefixSurfaces;
    // In their place with fixed places (FrameTables::Inputs::fixedPlaces): how
    // many instances the prefix has, and the sum of their contents' hashes.
    uint64_t prefixCount = 0, prefixContent = 0;
    size_t size() const {
      return head.size() + prefixInstances.bytes() + tailInstances.size() + prefixMaterials.bytes() +
             tailMaterials.size() + prefixSurfaces.bytes() + tailSurfaces.size() + frame.size();
    }
    template <class F> void segments(F &&f) const {
      auto whole = [](const std::vector<uint8_t> &v) { return Segment{v.data(), 1, v.size(), v.size()}; };
      f(whole(head));
      f(prefixInstances);
      f(whole(tailInstances));
      f(prefixMaterials);
      f(whole(tailMaterials));
      f(prefixSurfaces);
      f(whole(tailSurfaces));
      f(whole(frame));
    }
    bool equal(const SceneSignature &other) const {
      if (prefixCount != other.prefixCount || prefixContent != other.prefixContent || size() != other.size())
        return false;
      struct Cursor {
        std::vector<Segment> segments;
        size_t segment = 0, record = 0, offset = 0, position = 0;
        void normalize() {
          while (segment < segments.size() && (record >= segments[segment].count || !segments[segment].width)) {
            ++segment;
            record = offset = 0;
          }
        }
      } a, b;
      segments([&](Segment s) { a.segments.push_back(s); });
      other.segments([&](Segment s) { b.segments.push_back(s); });
      a.normalize();
      b.normalize();
      while (a.segment < a.segments.size() && b.segment < b.segments.size()) {
        const auto &x = a.segments[a.segment], &y = b.segments[b.segment];
        // The same bytes at the same stream position: skip the whole segment.
        if (!a.record && !a.offset && !b.record && !b.offset && a.position == b.position && x.data == y.data &&
            x.count == y.count && x.stride == y.stride && x.width == y.width) {
          a.position += x.bytes();
          b.position += y.bytes();
          a.record = x.count;
          b.record = y.count;
          a.normalize();
          b.normalize();
          continue;
        }
        const size_t n = std::min(x.width - a.offset, y.width - b.offset);
        if (std::memcmp(x.data + a.record * x.stride + a.offset, y.data + b.record * y.stride + b.offset, n))
          return false;
        a.position += n;
        b.position += n;
        if ((a.offset += n) == x.width)
          a.offset = 0, ++a.record;
        if ((b.offset += n) == y.width)
          b.offset = 0, ++b.record;
        a.normalize();
        b.normalize();
      }
      return true;
    }
    // The concatenated bytes (tests and diagnostics).
    std::vector<uint8_t> bytes() const {
      std::vector<uint8_t> out;
      segments([&](Segment s) {
        for (size_t i = 0; i < s.count; ++i)
          out.insert(out.end(), s.data + i * s.stride, s.data + i * s.stride + s.width);
      });
      return out;
    }
  };

  template <class Env> class FrameTables {
  public:
    using View = typename Env::View;
    using VertexTable = typename Env::VertexTable;
    using Span = scene::TraceFrame::InstanceList::ConstSpan;
    using MapKey = std::tuple<const scene::Texture *, uint8_t, uint8_t, uint8_t>;
    struct Flags {
      bool blended = false, decal = false, receivers = false;
      bool usesAnimationTime = false;
      // Opaque surfaces that hold SHARC entries only with sharcGlossySurfaces
      // (static, smoother than the policy's roughness) or sharcDynamicSurfaces
      // (moving; sharp ones need both).
      bool sharpReceivers = false, dynamicReceivers = false, dynamicSharpReceivers = false;
      bool subsurface = false; // a material scatters below its surface (scene::Material::subsurface)
      bool displacement = false; // a material is displaced (scene::displacedMaterial)
      // A blended layer shadow rays meet even with skipBlendedSecondaryRays
      // (blendedShadows): its instance is not wholly blended.
      bool shadowBlended = false;
      Flags &operator|=(const Flags &o) {
        blended |= o.blended;
        shadowBlended |= o.shadowBlended;
        decal |= o.decal;
        subsurface |= o.subsurface;
        displacement |= o.displacement;
        receivers |= o.receivers;
        usesAnimationTime |= o.usesAnimationTime;
        sharpReceivers |= o.sharpReceivers;
        dynamicReceivers |= o.dynamicReceivers;
        dynamicSharpReceivers |= o.dynamicSharpReceivers;
        return *this;
      }
      bool operator==(const Flags &) const = default;
    };
    static constexpr size_t flagCount = sizeof(Flags) / sizeof(bool);
    struct Inputs {
      scene::TraceFrame &frame;
      scene::StaticScene *statics = nullptr; // traced with the frame when frame.staticUnits
      scene::TemporalHistory &history;
      VertexTable &previousVertices, &pendingVertices;
      WorkerPool &workers;
      uint64_t serial = 0; // numbers this prepared frame
      bool pbrReuse = false; // reuseSignature() is wanted: pbrLocalReuse may be active
      bool digest = false;
      size_t textureLimit = 4096;
      uint64_t *materialTicks = nullptr, *temporalTicks = nullptr;
      // Texture motion in the motion vectors (Ray Reconstruction, which keeps
      // no separate albedo: textureMotion).
      bool textureMotion = false;
      // Static instances keep their places in the surface table and their
      // materials their texture slots: a change writes itself, not the whole
      // prefix. The table then has free entries (no instance points at them)
      // and the requests free slots (without a material). Not with `digest`,
      // whose value depends on the places.
      bool fixedPlaces = false;
      size_t sweepPace = places::leastPace; // (tests go slower)
    };
    // The static prefix: every traced unit of the persistent static set, laid
    // out as the rebuild path lays out a frame's first (static) instances.
    // Kept across frames while no unit changes.
    struct Prefix {
      uint64_t generation = 0;
      std::vector<TraceSurface> surfaces;
      std::vector<PrimaryDraw> primary;
      std::vector<InstanceInput> inputs;
      std::vector<uint8_t> staticBytes, instanceBytes, materialBytes;
      std::vector<DescriptorRequest> requests;
      std::unordered_map<const scene::Material *, MaterialSlots> materials;
      std::map<MapKey, uint32_t> maps;
      std::vector<uint32_t> first; // by unit slot: its first surface, or ~0u
      size_t instances = 0;
      Flags flags;
      uint64_t geometryDigest = seed;
      size_t used = 0; // surfaces that are a shown instance's
      // With fixed places a hidden instance (StaticScene::hidden) keeps its
      // surfaces, texture slots and records (Place::hidden). It is in none of
      // the counts, sums and flags here but `occupied`, used with hidden ones.
      size_t occupied = 0;
      // With fixed places. In trace order, beside inputs: each instance's
      // place. primary lies as surfaces do, primaryOrder lists it in trace
      // order. staticBytes, instanceBytes and materialBytes stay empty: the
      // sums of their hashes (Unit) stand for them.
      bool fixed = false;
      std::vector<Place> places;
      std::vector<uint32_t> primaryOrder;
      uint64_t staticContent = 0, sceneContent = 0;
      std::array<uint32_t, flagCount> flagUses{}; // instances with each flag
      uint32_t shellSurfaces = 0, shellReady = 0; // relief bit 17; of them with shell data
      struct Use {
        uint32_t units = 0;
        uint64_t content = 0;        // hash of its bytes in the signature, whatever its slots
        std::vector<uint32_t> slots; // its own requests, in the order assign() took them
        std::vector<MapKey> maps;    // the maps it shares
      };
      std::unordered_map<const scene::Material *, Use> uses; // of each in materials
      std::map<MapKey, uint32_t> mapUses;
      std::set<uint32_t> freeRequests;
      places::Sweep sweep; // of the surfaces' free entries
    };
    // The frame's other instances (all of them without the static set).
    struct Tail {
      std::vector<TraceSurface> surfaces;
      std::vector<PrimaryDraw> primary;
      std::vector<InstanceInput> inputs[2];
      std::vector<uint8_t> staticBytes, dynamicBytes, instanceBytes, materialBytes;
      std::vector<DescriptorRequest> requests;
    };
    struct Statistics {
      // Static surfaces taken from kept tables, and written this frame
      // ((re)built units, or a new layout of the prefix).
      uint64_t staticReused = 0, staticRebuilt = 0, staticUnits = 0, rebuiltUnits = 0;
      uint64_t dynamicSurfaces = 0, temporalSurfaces = 0, relayouts = 0;
      uint64_t reuseSurfaces = 0; // hashed for the signature of pbrLocalReuse
      // The work on the prefix: surfaces written into it, those of them that
      // did not change but moved, instances whose records (places, TLAS
      // inputs) moved up or down, and materials that got texture slots.
      uint64_t prefixWrites = 0, movedSurfaces = 0, shiftedInstances = 0, assignedMaterials = 0;
      uint64_t tailMaterials = 0; // of the tail's materials, those given slots anew
      double staticMilliseconds = 0;
    };
    static constexpr uint64_t seed = 1469598103934665603ull;

    // Builds this frame's tables. The frame's instances are consumed (their
    // draws move into the temporal history), as by the rebuild path.
    void build(Env &env, const Inputs &in) {
      m_statistics = {};
      m_statics = in.frame.staticUnits ? in.statics : nullptr;
      dropLeft();
      std::vector<Span> spans;
      std::vector<uint32_t> dirty;
      const auto staticStart = std::chrono::steady_clock::now();
      if (m_statics) {
        m_torn |= std::exchange(m_unsettled, true);
        syncUnits(in, dirty);
        for (const uint32_t slot : dirty)
          spans.push_back(unitSpan(slot));
      } else {
        // Traced without the set: its units' history is not theirs this
        // frame, and the prefix is laid out again when they return.
        if (in.statics)
          in.statics->absent(in.serial);
        m_current.reset();
      }
      const size_t unitSpans = spans.size();
      for (size_t i = 0; i < in.frame.instances.size(); ++i)
        spans.push_back(in.frame.instances[i]);
      m_views.clear();
      m_statistics.staticMilliseconds +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - staticStart).count();
      // One lookup for both: new static views convert with the frame's.
      env.resolveViews(spans, m_views);
      if (m_statics) {
        const auto start = std::chrono::steady_clock::now();
        buildUnits(env, in, dirty);
        for (const uint32_t slot : m_readdress)
          readdress(slot);
        m_readdress.clear();
        hideAndShow(in, dirty);
        updateReuse(in.pbrReuse);
        updateTemporal(in);
        const bool fixed = in.fixedPlaces && !in.digest;
        bool whole = !m_current || m_current->fixed != fixed || m_torn || (m_layoutDirty && !fixed);
        if (!whole && (m_layoutDirty || m_current->sweep.way != places::Sweep::Way::none))
          whole = !patch(env, in, dirty);
        if (whole) {
          if (fixed)
            layoutFixed(env, in);
          else
            layout(env, in);
        }
        m_layoutDirty = false;
        if (fixed)
          makeRoom(in);
        m_prefixVersion += std::exchange(m_prefixPatched, false);
        m_statistics.staticUnits = m_current->instances;
        m_statistics.staticReused = m_current->used - std::min<uint64_t>(m_statistics.staticRebuilt, m_current->used);
        m_statics->acknowledge(in.serial);
        m_unsettled = false;
        m_statistics.staticMilliseconds +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      }
      m_tailViews.assign(m_views.begin() + unitSpans, m_views.end());
      buildTail(env, in);
      m_statistics.dynamicSurfaces = m_tail.surfaces.size();
    }

    // Validation: lays the static prefix out from scratch through the rebuild
    // path's code (read-only: current views and history lookups) and compares
    // it with the kept one. Returns the first difference, or "".
    std::string validate(Env &env, const Inputs &in) const {
      if (!m_statics || !m_current)
        return {};
      if (m_current->fixed)
        return validateFixed(env, in);
      std::vector<Span> spans;
      for (const uint32_t slot : m_statics->order())
        if (!m_statics->units()[slot].singular && !m_statics->hidden(slot))
          spans.push_back(unitSpan(slot));
      std::vector<const View *> views;
      if (!env.findViews(spans, views))
        return "a static unit's view needs work";
      const auto &p = *m_current;
      std::vector<TraceSurface> surfaces;
      std::vector<PrimaryDraw> primary;
      std::vector<InstanceInput> inputs;
      std::vector<uint8_t> staticBytes, instanceBytes, materialBytes;
      std::vector<DescriptorRequest> requests;
      std::unordered_map<const scene::Material *, MaterialSlots> materials;
      std::map<MapKey, uint32_t> maps;
      std::vector<const MaterialSlots *> slots;
      Flags flags;
      uint64_t digest = seed;
      for (size_t i = 0; i < spans.size(); ++i) {
        for (const auto &surface : spans[i]) {
          flags |= surfaceFlags(surface.draw);
          auto [entry, first] = materials.try_emplace(surface.draw.material.get());
          if (first)
            entry->second =
                assign(surface.draw.material,
                       {.requests = requests, .bytes = materialBytes, .maps = maps, .limit = in.textureLimit}, env);
          slots.push_back(&entry->second);
        }
        flags.shadowBlended |= blendedShadows(spans[i]);
        if (in.digest)
          digest = scene::hashBytes(&views[i]->contentDigest, sizeof(views[i]->contentDigest), digest);
      }
      FactorCache factor;
      for (size_t i = 0, slot = 0; i < spans.size(); ++i) {
        const auto instance = spans[i];
        const auto &view = *views[i];
        const size_t base = surfaces.size(), primaryBase = primary.size(), bytes = staticBytes.size(),
                     scene = instanceBytes.size();
        surfaces.resize(base + groupCount(instance, view));
        primary.resize(primaryBase + instance.size());
        staticBytes.resize(bytes + staticInstanceBytes + staticSurfaceBytes * instance.size());
        instanceBytes.resize(scene + sceneInstanceBytes);
        InstanceInput input;
        fill(in, instance, view, instance[0].draw.instanceId, slots.data() + slot, surfaces.data() + base, base,
             primary.data() + primaryBase, input, staticBytes.data() + bytes, nullptr, instanceBytes.data() + scene,
             factor);
        inputs.push_back(input);
        slot += instance.size();
      }
      auto at = [](const char *what, size_t index) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s %zu differs", what, index);
        return std::string(text);
      };
      if (surfaces.size() != p.surfaces.size())
        return "surface count differs";
      for (size_t i = 0; i < surfaces.size(); ++i)
        if (std::memcmp(&surfaces[i], &p.surfaces[i], sizeof(TraceSurface)))
          return at("surface", i);
      if (primary.size() != p.primary.size())
        return "primary draw count differs";
      for (size_t i = 0; i < primary.size(); ++i) {
        const auto &a = primary[i], &b = p.primary[i];
        if (a.model != b.model || a.surfaceIndex != b.surfaceIndex || a.count != b.count || a.blended != b.blended)
          return at("primary draw", i);
      }
      if (inputs != p.inputs)
        return "static TLAS inputs differ";
      if (staticBytes != p.staticBytes)
        return "SHARC static geometry differs";
      if (instanceBytes != p.instanceBytes)
        return "scene instance signature differs";
      if (materialBytes != p.materialBytes)
        return "material signature differs";
      if (requests != p.requests)
        return "texture descriptors differ";
      if (!(flags == p.flags))
        return "surface flags differ";
      if (in.digest && digest != p.geometryDigest)
        return "geometry digest differs";
      return {};
    }

    // A BLAS was compacted: its device address changed.
    void compacted(const void *geometry) {
      const auto found = m_geometryUnits.find(geometry);
      if (found != m_geometryUnits.end())
        m_readdress.insert(m_readdress.end(), found->second.begin(), found->second.end());
    }
    // Forget every kept table (the views they refer to are gone).
    void reset() {
      m_units.clear();
      m_geometryUnits.clear();
      m_readdress.clear();
      m_current.reset();
      m_pool.clear();
      m_rescan = true;
      m_temporalSteady = false;
      m_temporalPending.clear();
      m_unitsReuse = 0;
      m_reuseKnown = false;
      m_gone.clear();
      m_releasing.clear();
      m_left.clear();
      dropTail(0);
    }

    const Prefix *prefix() const { return m_current.get(); }
    const Tail &tail() const { return m_tail; }
    Flags flags() const { return m_flags; }
    uint64_t geometryDigest() const { return m_geometryDigest; }
    uint64_t reuseSignature() const { return m_reuseSignature; }
    size_t prefixSurfaces() const { return m_current ? m_current->surfaces.size() : 0; }
    // The table's entries, free ones included; tracedSurfaces() without them.
    size_t surfaceCount() const { return prefixSurfaces() + m_tail.surfaces.size(); }
    size_t tracedSurfaces() const { return (m_current ? m_current->used : 0) + m_tail.surfaces.size(); }
    size_t primaryCount() const { return prefixPrimaries() + m_tail.primary.size(); }
    size_t instanceCount() const { return (m_current ? m_current->instances : 0) + m_tailInstances; }
    size_t requestCount() const { return (m_current ? m_current->requests.size() : 0) + m_tail.requests.size(); }
    const TraceSurface &surface(size_t i) const {
      const size_t prefix = prefixSurfaces();
      return i < prefix ? m_current->surfaces[i] : m_tail.surfaces[i - prefix];
    }
    const PrimaryDraw &primary(size_t i) const {
      const size_t prefix = prefixPrimaries();
      return i >= prefix        ? m_tail.primary[i - prefix]
             : m_current->fixed ? m_current->primary[m_current->primaryOrder[i]]
                                : m_current->primary[i];
    }
    // (With fixed places a free slot's has no material.)
    const DescriptorRequest &request(size_t i) const {
      const size_t prefix = m_current ? m_current->requests.size() : 0;
      return i < prefix ? m_current->requests[i] : m_tail.requests[i - prefix];
    }
    // Keyed by the existing albedo descriptor, so shared materials need no
    // per-instance optical payload or extra indirection index. Dry scenes
    // return no records and allocate no optional GPU buffer.
    std::vector<SheetMaterial> sheetMaterials() const {
      std::vector<SheetMaterial> result;
      for (size_t i = 0; i < requestCount(); ++i) {
        const auto &entry = request(i);
        if (!entry.material || entry.kind != DescriptorRequest::Albedo || entry.material->thinWallThickness <= 0)
          continue;
        const auto optical = sheetMaterial(*entry.material);
        if (optical.parameters[1] <= 0)
          continue;
        if (result.empty())
          result.resize(requestCount());
        result[i] = optical;
      }
      return result;
    }
    // The static TLAS inputs (hidden ones marked) and SHARC bytes: the prefix's, or the tail's
    // without the static set (a frame with the set has no other static ones).
    const std::vector<InstanceInput> &staticInputs() const { return m_current ? m_current->inputs : m_tail.inputs[0]; }
    // Whether any of them is to be traced (not hidden).
    bool anyStatic() const { return m_current ? m_current->instances != 0 : !m_tail.inputs[0].empty(); }
    const std::vector<InstanceInput> &dynamicInputs() const { return m_tail.inputs[1]; }
    // (Empty for a prefix with fixed places: staticContent().)
    const std::vector<uint8_t> &staticBytes() const { return m_current ? m_current->staticBytes : m_tail.staticBytes; }
    // With Inputs::fixedPlaces: equal while the static instances' SHARC bytes
    // are, wherever they lie, with or without the static set.
    uint64_t staticContent() const { return m_current ? m_current->staticContent : m_tailStaticContent; }
    // The prefix's surfaces, or its requests, that changed after a version
    // (prefixVersion()). False: all of them may have.
    bool changedSurfaces(uint64_t version, uint32_t gap, std::vector<Range> &out) const {
      return m_current && m_current->fixed && version && m_surfaceLog.since(version, gap, out) &&
             within(out, m_current->surfaces.size());
    }
    bool changedRequests(uint64_t version, std::vector<Range> &out) const {
      return m_current && m_current->fixed && version && m_requestLog.since(version, 0, out) &&
             within(out, m_current->requests.size());
    }
    const std::vector<uint8_t> &dynamicBytes() const { return m_tail.dynamicBytes; }
    // Nonzero while the static inputs and bytes are those of one kept prefix:
    // equal generations mean equal contents (with fixed places the inputs'
    // only; the bytes have staticContent()).
    uint64_t staticGeneration() const { return m_current ? m_current->generation : 0; }
    // Changes whenever the prefix's surfaces do (a layout, or patched
    // temporal fields); 0 without a prefix.
    uint64_t prefixVersion() const { return m_current ? m_prefixVersion : 0; }
    // Adds the instance, material and surface segments to a signature.
    void signature(SceneSignature &out) const {
      out.tailInstances = m_tail.instanceBytes;
      out.tailMaterials = m_tail.materialBytes;
      out.tailSurfaces.resize(m_tail.surfaces.size() * sceneSurfaceBytes);
      for (size_t i = 0; i < m_tail.surfaces.size(); ++i)
        std::memcpy(out.tailSurfaces.data() + i * sceneSurfaceBytes, &m_tail.surfaces[i], sceneSurfaceBytes);
      if (m_current) {
        const auto &p = *m_current;
        if (p.fixed) {
          // Changed in place from frame to frame: nothing here points into it.
          out.prefix.reset();
          out.prefixInstances = out.prefixMaterials = out.prefixSurfaces = {};
          out.prefixCount = p.instances;
          out.prefixContent = p.sceneContent;
        } else {
          out.prefix = m_current;
          out.prefixInstances = {p.instanceBytes.data(), 1, p.instanceBytes.size(), p.instanceBytes.size()};
          out.prefixMaterials = {p.materialBytes.data(), 1, p.materialBytes.size(), p.materialBytes.size()};
          out.prefixSurfaces = {reinterpret_cast<const uint8_t *>(p.surfaces.data()), p.surfaces.size(),
                                sizeof(TraceSurface), sceneSurfaceBytes};
        }
      } else {
        out.prefix.reset();
        out.prefixInstances = out.prefixMaterials = out.prefixSurfaces = {};
      }
      // An empty frame uploads (and signs) one default surface.
      if (!surfaceCount()) {
        const TraceSurface empty{};
        out.tailSurfaces.assign(reinterpret_cast<const uint8_t *>(&empty),
                                reinterpret_cast<const uint8_t *>(&empty) + sceneSurfaceBytes);
      }
    }
    const Statistics &statistics() const { return m_statistics; }
    // Displaced surfaces in a prefix with fixed places, and those with shell data.
    std::pair<uint32_t, uint32_t> prefixShells() const {
      return m_current ? std::pair{m_current->shellSurfaces, m_current->shellReady} : std::pair<uint32_t, uint32_t>{};
    }
    // remixapi_InstanceInfoWoundCutEXT: the frame's wound records (first
    // table index, count; woundFields) and the vertices they evaluate.
    std::pair<size_t, size_t> woundRecords() const { return m_records; }
    size_t woundVertices() const { return m_woundVertices; }

  private:
    // (A table may have become shorter since a change.)
    static bool within(std::vector<Range> &ranges, size_t size) {
      for (auto &range : ranges)
        range.count = range.first < size ? std::min(range.count, uint32_t(size - range.first)) : 0;
      std::erase_if(ranges, [](const Range &range) { return !range.count; });
      return true;
    }
    size_t prefixPrimaries() const {
      return !m_current ? 0 : m_current->fixed ? m_current->primaryOrder.size() : m_current->primary.size();
    }
    struct FactorCache {
      uint32_t decoded = 0;
      bool valid = false;
      float values[4] = {};
    };
    // A unit's tables, laid out as if it were a frame's only instance. The
    // material slot fields are placeholders until layout() copies the frame's.
    struct Unit {
      uint64_t generation = 0; // of the StaticUnit these were built from
      bool built = false, traced = false;
      const View *view = nullptr;
      const void *geometry = nullptr;
      std::vector<TraceSurface> surfaces; // one per geometry group
      std::vector<uint16_t> material;     // local material of each entry
      std::vector<uint16_t> source;       // unit surface of each entry
      std::vector<PrimaryDraw> primary;   // surfaceIndex relative to the unit
      InstanceInput input;                // customIndex relative to the unit
      std::vector<uint8_t> staticBytes;
      uint8_t scene[sceneInstanceBytes] = {};
      std::vector<std::shared_ptr<scene::Material>> materials; // distinct, in first-use order
      Flags flags;
      uint64_t contentDigest = 0;
      uint64_t reuse = 0;                                  // its part of the signature of pbrLocalReuse
      bool reused = false;                                 // reuse is worked out, and part of m_unitsReuse
      // Its instance is hidden: in no sum and no TLAS (Prefix::occupied).
      bool hidden = false;
      // With fixed places: it is in the prefix, with these parts of its sums.
      bool placed = false;
      uint64_t staticHash = 0, sceneHash = 0;
      std::shared_ptr<const scene::StaticUnitState> state; // recorded for its history
      // Temporal fields are the steady ones: the committed frame traced this
      // very state, so they change only with the unit or the history.
      bool temporalFinal = false;
    };
    struct Layout {
      size_t surface = 0, primary = 0, input = 0, staticOffset = 0, dynamicOffset = 0, slot = 0;
      size_t record = 0, woundVertex = 0; // its first wound record (after the frame's surfaces), wound vertex
      uint64_t temporalId = 0;            // 0: it gains no history
    };
    struct Placement {
      uint32_t slot = 0;
      size_t surface = 0, primary = 0, bytes = 0, materials = 0; // materials: first entry in m_placementSlots
    };

    // Whether shadow rays left without wholly blended instances
    // (skipBlendedSecondaryRays, InstanceInput::blended) still meet a blended
    // layer of this instance: one beside an opaque surface or drawing caustics.
    template <class Instance> static bool blendedShadows(const Instance &instance) {
      auto layer = [](const auto &surface) { return surface.draw.blend.enabled && !surface.draw.decal; };
      return std::any_of(instance.begin(), instance.end(), layer) &&
             !std::all_of(instance.begin(), instance.end(), [&](const auto &surface) {
               return layer(surface) && !surface.draw.material->caustics;
             });
    }
    static Flags surfaceFlags(const scene::Draw &surface) {
      const auto &material = *surface.material;
      Flags f;
      f.blended = surface.blend.enabled;
      f.decal = surface.decal;
      // Unused textures/layers do not advance the procedural material clock.
      f.usesAnimationTime = detail::hasScrollingNormals(material) || detail::hasScrollingTint(material) ||
                            material.portalRim || (material.iridescence.strength > 0 &&
                            material.iridescence.flowAmplitude != 0 && material.iridescence.flowSpeed != 0) ||
                            (material.colorModulation &&
                             (material.colorModulation->scroll[0] != 0 || material.colorModulation->scroll[1] != 0));
      f.subsurface = material.subsurface.weight > 0;
      f.displacement = scene::displacedMaterial(material);
      const float effectiveRoughness =
          std::clamp(material.roughness * material.roughnessScale + material.roughnessBias, 0.f, 1.f);
      const bool rough =
          !material.pbr || material.roughnessTexture || effectiveRoughness >= REMIX_SHARC_PBR_MIN_ROUGHNESS;
      const bool opaque = !surface.blend.enabled, fixed = surface.classification == 0;
      f.receivers = fixed && opaque && rough;
      f.sharpReceivers = fixed && opaque && !rough;
      f.dynamicReceivers = !fixed && opaque && rough;
      f.dynamicSharpReceivers = !fixed && opaque && !rough;
      return f;
    }

    // A material's slot fields that do not depend on descriptor numbering.
    static MaterialSlots values(const scene::Material &material) {
      MaterialSlots entry;
      detail::materialFields(material, entry.pbr, entry.decode, entry.maps[3]);
      entry.sheet = sheetMaterial(material);
      detail::filmFields(material, entry.film, entry.filmMaps);
      detail::subsurfaceFields(material, entry.subsurface, entry.subsurfaceColor, entry.subsurfaceThin,
                               entry.subsurfaceMaps);
      if (detail::flows(material))
        detail::flowFields(*material.normalFlow, entry.subsurfaceColor, entry.subsurfaceThin, entry.subsurfaceMaps);
      const auto decode = scene::materialDecode(material);
      std::copy_n(material.emission, 3, entry.emission);
      entry.emission[3] = decode.selfIlluminationScale;
      entry.pbrScaleBias[0] = material.roughnessScale;
      entry.pbrScaleBias[1] = material.roughnessBias;
      entry.pbrScaleBias[2] = material.metallicScale;
      entry.pbrScaleBias[3] = material.metallicBias;
      std::copy_n(material.albedoBias, 3, entry.pbrSurface);
      entry.pbrSurface[3] = material.normalStrength;
      detail::reliefFields(material, entry.relief);
      detail::layerFields(material, entry.layers);
      return entry;
    }

    // The material's slot fields at its first use in a frame: descriptors are
    // numbered from base + requests.size(), fingerprints appended to bytes.
    // maps deduplicates PBR maps; prefixMaps holds the prefix's.
    struct SlotWriter {
      std::vector<DescriptorRequest> &requests;
      std::vector<uint8_t> &bytes;
      std::map<MapKey, uint32_t> &maps;
      size_t base = 0, limit = 0;
      const std::map<MapKey, uint32_t> *prefixMaps = nullptr;
      std::set<uint32_t> *free = nullptr;     // slots to take, the lowest first, before the list grows
      std::vector<uint32_t> *taken = nullptr; // the slots only this material uses
      std::vector<MapKey> *shared = nullptr;  // its maps, each once
    };
    static MaterialSlots assign(const std::shared_ptr<scene::Material> &source, const SlotWriter &out, Env &env) {
      auto &bytes = out.bytes;
      const auto &material = *source;
      auto append = [&](const void *data, size_t size) {
        const auto *p = static_cast<const uint8_t *>(data);
        bytes.insert(bytes.end(), p, p + size);
      };
      auto place = [&](DescriptorRequest request) {
        if (out.free && !out.free->empty()) {
          const uint32_t index = *out.free->begin();
          out.free->erase(out.free->begin());
          out.requests[index] = std::move(request);
          return index;
        }
        const size_t index = out.base + out.requests.size();
        if (index >= out.limit)
          env.tooManyObjects();
        out.requests.push_back(std::move(request));
        return uint32_t(index);
      };
      auto own = [&](DescriptorRequest request) {
        const uint32_t index = place(std::move(request));
        if (out.taken)
          out.taken->push_back(index);
        return index;
      };
      TraceSurface value;
      value.textureState[0] = own({source, nullptr, DescriptorRequest::Albedo});
      const auto fingerprint = material.texture->fingerprint();
      append(&fingerprint, sizeof(fingerprint));
      const uint8_t sampler[] = {material.filter, material.wrapU, material.wrapV};
      append(sampler, sizeof(sampler));
      detail::materialFields(material, value.pbr, value.material, value.pbrTextures[3]);
      const auto optical = sheetMaterial(material);
      if (optical.parameters[1] > 0)
        append(&optical, sizeof(optical));
      detail::filmFields(material, value.film, value.filmMaps);
      detail::subsurfaceFields(material, value.subsurface, value.subsurfaceColor, value.subsurfaceThin,
                               value.subsurfaceMaps);
      const auto decode = scene::materialDecode(material);
      // The roughness, metallic and normal maps, the film's thickness map, the
      // subsurface maps, then a displaced material's relief field.
      const auto &sss = material.subsurface;
      detail::reliefFields(material, value.relief);
      const std::shared_ptr<scene::Texture> none;
      const scene::NormalFlow *flow = detail::flows(material) ? material.normalFlow.get() : nullptr;
      const std::shared_ptr<scene::Texture> *textures[] = {&material.roughnessTexture,
                                                           &material.metallicTexture,
                                                           &material.normalTexture,
                                                           &material.iridescence.thicknessTexture,
                                                           &sss.transmittanceTexture,
                                                           &sss.thicknessTexture,
                                                           sss.diffusionProfile ? &sss.radiusTexture
                                                                                : &sss.singleScatteringAlbedoTexture,
                                                           &material.reliefField,
                                                           &material.openPbr.weightTexture,
                                                           &material.openPbr.tintTexture,
                                                           &material.openPbr.specularTexture,
                                                           &material.openPbr.coatTexture,
                                                           &material.openPbr.roughnessTexture,
                                                           &material.openPbr.coatNormalTexture,
                                                           &material.openPbr.tangentTexture,
                                                           &material.openPbr.coatTangentTexture,
                                                           &material.openPbr.indexTexture,
                                                           &material.openPbr.transmissionTexture,
                                                           &material.openPbr.scatterTexture,
                                                           flow ? &flow->flow : &none,
                                                           flow ? &flow->noise : &none};
      uint32_t filmMap = 0, reliefMap = 0, layerMap = 0, tintMap = 0, layerMaps[9] = {}, flowMaps[2] = {};
      uint32_t *slotsOut[] = {&value.pbrTextures[0],    &value.pbrTextures[1],    &value.pbrTextures[2],
                              &filmMap,                 &value.subsurfaceMaps[0], &value.subsurfaceMaps[1],
                              &value.subsurfaceMaps[2], &reliefMap,               &layerMap,
                              &tintMap,                 &layerMaps[0],            &layerMaps[1],
                              &layerMaps[2],            &layerMaps[3],            &layerMaps[4],
                              &layerMaps[5],            &layerMaps[6],            &layerMaps[7],
                              &layerMaps[8],            &flowMaps[0],             &flowMaps[1]};
      for (unsigned i = 0; i < 21; ++i) {
        const auto &map = *textures[i];
        if (!map || (i == 3 && value.film[0] <= 0) || (i > 3 && i < 7 && value.subsurface[3] <= 0) ||
            (i == 7 && !value.relief[1] && !value.relief[2]) || (i >= 8 && i < 19 && !material.openPbr.enabled))
          continue;
        const MapKey key{map.get(), material.filter, material.wrapU, material.wrapV};
        if (out.prefixMaps)
          if (const auto found = out.prefixMaps->find(key); found != out.prefixMaps->end()) {
            *slotsOut[i] = found->second + 1;
            continue;
          }
        auto index = out.maps.find(key);
        const bool added = index == out.maps.end();
        if (added)
          index = out.maps.emplace(key, place({source, textures[i], DescriptorRequest::Map})).first;
        if (out.shared && std::find(out.shared->begin(), out.shared->end(), key) == out.shared->end())
          out.shared->push_back(key);
        if (added) {
          const auto mapFingerprint = map->fingerprint();
          append(&mapFingerprint, sizeof(mapFingerprint));
        }
        *slotsOut[i] = index->second + 1;
      }
      value.filmMaps[3] |= filmMap;
      if (flow) {
        detail::flowFields(*flow, value.subsurfaceColor, value.subsurfaceThin, value.subsurfaceMaps);
        std::copy_n(flowMaps, 2, value.subsurfaceMaps);
      }
      // The slot + 1 fits 16 bits (textureLimit is far below); beyond, the
      // surface is not displaced.
      if (reliefMap && reliefMap < 0x10000u)
        value.relief[0] |= reliefMap;
      else
        std::fill_n(value.relief, 4, 0u);
      // A gradient map's or portal rim's textures, each through its own
      // sampler (a sampler material's albedo descriptor), in the film's fields.
      auto sampled = [&](const std::shared_ptr<scene::Material> &sampler) {
        const uint32_t index = own({sampler, nullptr, DescriptorRequest::Albedo});
        const auto samplerFingerprint = sampler->texture->fingerprint();
        append(&samplerFingerprint, sizeof(samplerFingerprint));
        return index;
      };
      if (material.portalRim)
        detail::portalRimFields(*material.portalRim, sampled(material.portalRim->rampSampler), value.film,
                                value.filmMaps);
      if (material.solidEnergy) {
        const auto &e = *material.solidEnergy;
        const uint32_t detail1 = sampled(e.detail1Sampler), detail2 = sampled(e.detail2Sampler);
        detail::solidEnergyFields(e, detail1, detail2, value.film, value.filmMaps);
      }
      if (decode.flags & scene::MaterialDecode::refractTint) {
        // A fog body's refraction tint and fog start in the film's fields
        // (pathtrace.comp sheetBody); a fog body has no film.
        value.film[0] = 0;
        std::copy_n(material.refractTint, 3, value.film + 1);
        std::memcpy(&value.filmMaps[0], &material.fogStart, sizeof(float));
      }
      if (material.blendModulation && material.colorModulation) {
        const uint32_t second = sampled(material.colorModulation->sampler);
        const uint32_t mask = sampled(material.blendModulation->sampler);
        detail::layerModulationFields(*material.colorModulation, second, *material.blendModulation, mask, value.film,
                                      value.filmMaps);
      } else if (material.blendModulation) {
        detail::blendModulationFields(*material.blendModulation, sampled(material.blendModulation->sampler),
                                      value.film, value.filmMaps);
      } else if (material.colorModulation) {
        detail::colorModulationFields(*material.colorModulation, sampled(material.colorModulation->sampler),
                                      value.film, value.filmMaps);
      }
      if (material.gradient) {
        const auto &g = *material.gradient;
        const uint32_t gradient = sampled(g.gradientSampler);
        const uint32_t detail = g.detailSampler ? sampled(g.detailSampler) + 1 : 0;
        const uint32_t burn = g.burnSampler && g.burnStrength > 0 ? sampled(g.burnSampler) + 1 : 0;
        detail::gradientFields(g, gradient, detail, burn, value.film, value.filmMaps, value.gradient[0]);
      }
      std::copy_n(material.emission, 3, value.emission);
      value.emission[3] = decode.selfIlluminationScale;
      if (material.emissionTexture &&
          (material.selfIllumination || material.emission[0] > 0 || material.emission[1] > 0 ||
           material.emission[2] > 0)) {
        value.textureState[2] = own({source, nullptr, DescriptorRequest::Emission}) + 1;
        const auto emissionFingerprint = material.emissionTexture->fingerprint();
        append(&emissionFingerprint, sizeof(emissionFingerprint));
      }
      MaterialSlots entry;
      entry.albedo = value.textureState[0];
      entry.emissive = value.textureState[2];
      entry.burn = value.gradient[0];
      std::copy_n(value.pbr, 4, entry.pbr);
      std::copy_n(value.material, 4, entry.decode);
      std::copy_n(value.pbrTextures, 4, entry.maps);
      std::copy_n(value.emission, 4, entry.emission);
      entry.sheet = optical;
      std::copy_n(value.film, 4, entry.film);
      std::copy_n(value.filmMaps, 4, entry.filmMaps);
      std::copy_n(value.subsurface, 4, entry.subsurface);
      std::copy_n(value.subsurfaceColor, 4, entry.subsurfaceColor);
      std::copy_n(value.subsurfaceThin, 4, entry.subsurfaceThin);
      std::copy_n(value.subsurfaceMaps, 4, entry.subsurfaceMaps);
      entry.pbrScaleBias[0] = material.roughnessScale;
      entry.pbrScaleBias[1] = material.roughnessBias;
      entry.pbrScaleBias[2] = material.metallicScale;
      entry.pbrScaleBias[3] = material.metallicBias;
      std::copy_n(material.albedoBias, 3, entry.pbrSurface);
      entry.pbrSurface[3] = material.normalStrength;
      std::copy_n(value.relief, 4, entry.relief);
      detail::layerFields(material, entry.layers);
      // (Each slot + 1 fits 16 bits, as the relief map's; beyond, no map.)
      const auto slot = [](uint32_t map) { return map < 0x10000u ? map : 0; };
      entry.layers[7] = slot(layerMap) | slot(tintMap) << 16;
      entry.layers[8] = slot(layerMaps[0]) | slot(layerMaps[1]) << 16;
      entry.layers[9] = slot(layerMaps[2]) | slot(layerMaps[3]) << 16;
      entry.layers[10] |= slot(layerMaps[4]);
      entry.layers[15] |= slot(layerMaps[5]);
      entry.layers[16] = slot(layerMaps[6]) | slot(layerMaps[7]) << 16;
      entry.layers[17] = slot(layerMaps[8]);
      append(entry.pbrScaleBias, sizeof(entry.pbrScaleBias));
      append(entry.pbrSurface, sizeof(entry.pbrSurface));
      append(entry.relief, sizeof(entry.relief));
      append(entry.layers, sizeof(entry.layers));
      return entry;
    }

    // Table entries of an instance: each surface takes its geometry groups.
    static size_t groupCount(Span instance, const View &view) {
      const auto &geometry = *view.geometry;
      size_t count = 0, groupIndex = 0;
      for (const auto &preparedSurface : instance) {
        do
          ++count, ++groupIndex;
        while (groupIndex < geometry.groups.size() &&
               geometry.groups[groupIndex].surface == preparedSurface.draw.surfaceIndex);
      }
      return count;
    }

    // A surface's temporal fields: the committed frame's model and vertex
    // buffer when its geometry corresponds (the history tables, or the static
    // set's own history).
    void temporal(const Inputs &in, const scene::Draw &surface, uint64_t temporalId, TraceSurface &value,
                  const std::array<float, 4> *uv = nullptr) const {
      value.previousVertices = 0;
      value.previousModel = {};
      value.textureState[3] = 0;
      if (const auto *previous = in.history.previousGeometry(surface, temporalId)) {
        if (in.textureMotion && uv)
          value.textureState[3] = detail::textureMotion(surface, *uv, *previous);
        const scene::TemporalHistory::Key key{temporalId, surface.instanceIndex, surface.surfaceIndex};
        if (const auto *old = in.previousVertices.find(key)) {
          value.previousVertices = (*old)->address;
          value.previousModel = previous->draw.model;
        } else if (in.statics) {
          if (const uint64_t address = in.statics->previousVertices(key)) {
            value.previousVertices = address;
            value.previousModel = previous->draw.model;
          }
        }
      }
    }

    // One instance's ranges, as the rebuild path writes them. slots: the
    // material slot of each surface. recordOut: with a wound cut, a wound
    // record per surface (recordIndex: the first's table index; cut: the
    // cut texture's slot; woundVertex: its first wound vertex); null leaves
    // it uncut.
    void fill(const Inputs &in, Span instance, const View &view, uint64_t temporalId, const MaterialSlots *const *slots,
              TraceSurface *surfaceOut, size_t surfaceBase, PrimaryDraw *primaryOut, InstanceInput &input,
              uint8_t *staticCursor, uint8_t *dynamicCursor, uint8_t *sceneCursor, FactorCache &factor,
              TraceSurface *recordOut = nullptr, size_t recordIndex = 0, uint32_t cut = 0,
              size_t woundVertex = 0) const {
      const auto &draw = instance[0].draw;
      const auto &geometry = *view.geometry;
      const auto &model = draw.model;
      auto write = [](uint8_t *&cursor, const void *data, size_t size) {
        std::memcpy(cursor, data, size);
        cursor += size;
      };
      if (draw.classification == 1) {
        write(dynamicCursor, &draw.instanceId, sizeof(draw.instanceId));
        write(dynamicCursor, &draw.instanceIndex, sizeof(draw.instanceIndex));
        write(dynamicCursor, model.data(), sizeof(model));
        write(dynamicCursor, &geometry.revision, sizeof(geometry.revision));
        write(dynamicCursor, &geometry.fingerprint, sizeof(geometry.fingerprint));
      }
      if (draw.classification == 0) {
        write(staticCursor, &draw.instanceId, sizeof(draw.instanceId));
        write(staticCursor, &draw.instanceIndex, sizeof(draw.instanceIndex));
        write(staticCursor, model.data(), sizeof(model));
        const auto identity = reinterpret_cast<uintptr_t>(draw.mesh.get());
        write(staticCursor, &identity, sizeof(identity));
        write(staticCursor, &geometry.revision, sizeof(geometry.revision));
        write(staticCursor, &geometry.fingerprint, sizeof(geometry.fingerprint));
      }
      float scale = 0;
      for (int c = 0; c < 3; ++c)
        scale = std::max(scale, std::hypot(model[c * 4], model[c * 4 + 1], model[c * 4 + 2]));
      input = {
          draw.instanceId, geometry.accel->address, draw.instanceIndex, uint32_t(surfaceBase), model,
          geometry.diagonal * scale, geometry.revision,
          std::none_of(instance.begin(), instance.end(), [](const auto &surface) { return surface.draw.doubleSided; }),
          // Wholly blended instances may be left out of shadow and bounce rays
          // (skipBlendedSecondaryRays); surfaces drawing caustics stay in them, the
          // light through them carrying the caustics.
          std::all_of(instance.begin(), instance.end(), [](const auto &surface) {
            return surface.draw.blend.enabled && !surface.draw.decal && !surface.draw.material->caustics;
          })};
      input.viewModel = draw.viewModel;
      input.reflectionOnly = draw.reflectionOnly;
      input.cameraOnly = std::all_of(instance.begin(), instance.end(), [](const auto &surface) {
        const auto &material = *surface.draw.material;
        return surface.draw.cameraOnly || (material.rayPortal && !material.rayPortalOverOpaque);
      });
      // A backdrop portal or a backdrop behind one (remixapi_InstanceInfoBackdropEXT):
      // every candidate is tested, the portal never a hit and the backdrop one
      // only for a camera ray past a portal (pathtrace.comp queryScene).
      const bool backdropTested = std::any_of(instance.begin(), instance.end(),
                                              [](const auto &surface) { return surface.draw.backdrop >= 2; });
      input.decal =
          std::all_of(instance.begin(), instance.end(), [](const auto &surface) { return surface.draw.decal; });
      // A wound cut is tested at every candidate: never opaque in traversal.
      const bool wounded = recordOut && draw.wound;
      // A blended layer's micromap (scene/opacity.cpp) settles only where it
      // never shows; every other candidate is its layer test, never opaque.
      const bool layered = std::any_of(instance.begin(), instance.end(),
                                       [](const auto &surface) { return surface.draw.blendedCoverage(); });
      input.noOpaque = wounded || backdropTested || layered;
      write(sceneCursor, model.data(), sizeof(model));
      write(sceneCursor, &view.fingerprint, sizeof(view.fingerprint));
      write(sceneCursor, &draw.instanceId, sizeof(draw.instanceId));
      write(sceneCursor, &draw.instanceIndex, sizeof(draw.instanceIndex));
      write(sceneCursor, &draw.classification, sizeof(draw.classification));
      size_t groupIndex = 0, next = surfaceBase, slot = 0;
      TraceSurface *out = surfaceOut;
      for (const auto &preparedSurface : instance) {
        const auto &surface = preparedSurface.draw;
        const auto &material = *surface.material;
        const auto &entry = *slots[slot++];
        TraceSurface value;
        value.textureState[0] = entry.albedo;
        value.textureState[2] = entry.emissive;
        value.gradient[0] = entry.burn;
        std::copy_n(entry.pbr, 4, value.pbr);
        std::copy_n(entry.decode, 4, value.material);
        std::copy_n(entry.maps, 4, value.pbrTextures);
        std::copy_n(entry.emission, 4, value.emission);
        std::copy_n(entry.film, 4, value.film);
        std::copy_n(entry.filmMaps, 4, value.filmMaps);
        std::copy_n(entry.subsurface, 4, value.subsurface);
        std::copy_n(entry.subsurfaceColor, 4, value.subsurfaceColor);
        std::copy_n(entry.subsurfaceThin, 4, value.subsurfaceThin);
        std::copy_n(entry.subsurfaceMaps, 4, value.subsurfaceMaps);
        std::copy_n(entry.pbrScaleBias, 4, value.pbrScaleBias);
        std::copy_n(entry.pbrSurface, 4, value.pbrSurface);
        std::copy_n(entry.relief, 4, value.relief);
        std::copy_n(entry.layers, 20, value.layers);
        value.vertices = view.vertices.at(surface.surfaceIndex)->address;
        value.model = surface.model;
        shellFields(view, surface.surfaceIndex, value);
        if (wounded) {
          value.textureState[1] = uint32_t(recordIndex);
          const auto vertices = uint32_t(surface.surface->vertices.size());
          *recordOut++ =
              detail::woundFields(*draw.wound, detail::bindPose(view, surface), cut, vertices, uint32_t(woundVertex));
          ++recordIndex;
          woundVertex += vertices;
        }
        const uint64_t debugKey[] = {surface.instanceId, surface.instanceIndex, surface.surfaceIndex};
        value.debugIdentity = scene::hashBytes(debugKey, sizeof(debugKey));
        value.indices = geometry.input->address + geometry.indexOffsets.at(surface.surfaceIndex);
        // A texture upload (including an unrelated animated tile in a shared
        // terrain atlas) does not change vertex correspondence. Keep motion and
        // let per-pixel depth/normal rejection, lighting confidence and TAA color
        // clipping respond to the shading that actually changed on screen.
        temporal(in, surface, temporalId, value, &preparedSurface.uv);
        std::copy_n(material.tint, 4, value.tint);
        std::copy(preparedSurface.uv.begin(), preparedSurface.uv.end(), value.uv);
        const auto &b = surface.blend;
        // Blend factors are nearly always the same constant: decode each once.
        if (b.factor != factor.decoded || !factor.valid) {
          factor.decoded = b.factor;
          factor.valid = true;
          factor.values[0] = detail::linear(float((b.factor >> 16) & 255) / 255);
          factor.values[1] = detail::linear(float((b.factor >> 8) & 255) / 255);
          factor.values[2] = detail::linear(float(b.factor & 255) / 255);
          factor.values[3] = float(b.factor >> 24) / 255;
        }
        std::copy_n(factor.values, 4, value.factor);
        // A gradient map's texture alpha is luminance, its composite opaque:
        // alpha arguments naming the texture (1) read 1 instead (0), and
        // candidate tests sample nothing for them.
        const auto alphaArg = [&](uint32_t arg) { return material.gradient && arg == 1 ? 0u : arg; };
        value.state[0] = (b.colorOp & 3u) | (b.colorOp & 4u) << 10 | (b.alphaOpTexture & 4u) << 11 | b.color1 << 2 |
                         b.color2 << 4 | (b.alphaOpTexture & 3u) << 6 | alphaArg(b.alpha1) << 8 |
                         alphaArg(b.alpha2) << 10 | detail::additiveBits(surface);
        value.state[1] = surface.ignoreAlpha ? 7 : surface.alphaOverride ? surface.compare : material.compare;
        const float reference = surface.alphaOverride ? surface.reference : material.reference;
        std::memcpy(&value.state[2], &reference, 4);
        value.state[3] = uint32_t(surface.ignoreAlpha) | uint32_t(b.enabled) << 1 | uint32_t(surface.doubleSided) << 2 |
                         uint32_t(material.transmission) << 3 | uint32_t(draw.classification == 0) << 4 |
                         uint32_t(material.translucent && !surface.decal) << 5 | uint32_t(surface.decal) << 6 |
                         (surface.decal ? detail::decalMode(b) : 0u) << 7 |
                         // Bit 11: light through it draws caustics.
                         uint32_t(material.caustics) << 11 |
                         // Bits 12-14: the screen camera slot + 1 it shows (0: none).
                         uint32_t(material.screenCamera) << 12 |
                         // Bit 15: reflection-only (Draw::reflectionOnly): its paint
                         // coats only reflection-only receivers.
                         uint32_t(draw.reflectionOnly) << 15 |
                         // remixapi_InstanceInfoMaskEXT CUT: the group (bits 16-21) whose
                         // coverage hides the surface from camera rays.
                         uint32_t(surface.cutGroup) << 16 |
                         // Bits 22-25: the ray portal index + 1 it opens (0: none;
                         // scene/portals.h).
                         uint32_t(material.rayPortal) << 22 |
                         // Bit 26: a ray portal over an opaque surface (its MaterialInfo
                         // chains the portal extension): what it shows takes its albedo.
                         uint32_t(material.rayPortal != 0 && material.rayPortalOverOpaque) << 26 |
                         // Bit 29: what it shows takes view effects (gradient[1..3]).
                         uint32_t(material.viewEffects) << 29 |
                         // Bit 30: multiplicative paint with a finish
                         // (remixapi_MaterialInfoPaintFinishEXT): its roughness and
                         // metalness replace its receiver's where it covers.
                         uint32_t(surface.decal && detail::decalMode(b) != 0 && material.paintFinish) << 30 |
                         // remixapi_InstanceInfoCameraCullingEXT (bits 9-10): camera rays
                         // skip its back faces / its parts in clusters the camera cannot see.
                         uint32_t(surface.cameraCull & 3u) << 9 |
                         // remixapi_InstanceInfoBackdropEXT role (bits 27-28).
                         uint32_t(draw.backdrop & 3u) << 27;

        // remixapi_MaterialInfoViewEffectsEXT (state.w bit 29): half2(tint r, g),
        // half2(tint b, saturation), half2(contrast, chromatic aberration in
        // pixels of a 1920-wide output).
        if (material.viewEffects) {
          const auto &view = material.view;
          value.gradient[1] = detail::halfBits(view.tint[0]) | detail::halfBits(view.tint[1]) << 16;
          value.gradient[2] = detail::halfBits(view.tint[2]) | detail::halfBits(view.saturation) << 16;
          value.gradient[3] = detail::halfBits(view.contrast) | detail::halfBits(view.chromaticAberration * 1920) << 16;
        }
        if (draw.classification == 0) {
          write(staticCursor, value.tint, sizeof(value.tint));
          write(staticCursor, value.factor, sizeof(value.factor));
          write(staticCursor, value.state, sizeof(value.state));
          write(staticCursor, value.material, sizeof(value.material));
          write(staticCursor, value.pbrScaleBias, sizeof(value.pbrScaleBias));
          write(staticCursor, value.pbrSurface, sizeof(value.pbrSurface));
          write(staticCursor, value.layers, sizeof(value.layers));
          write(staticCursor, &entry.sheet, sizeof(entry.sheet));
        }
        *primaryOut = {model,     uint32_t(next), uint32_t(surface.surface->indices.size()),
                       b.enabled, draw.viewModel, draw.reflectionOnly, draw.backdrop};
        primaryOut->solid = value.state[1] == 7 && !b.enabled && !surface.cutGroup && !value.textureState[1] &&
                            !(surface.cameraCull & 3u) && !(draw.backdrop & 3u);
        if (!geometry.deform) {
          primaryOut->bounded = true;
          std::copy_n(geometry.buildLow.begin(), 3, primaryOut->low);
          std::copy_n(geometry.buildHigh.begin(), 3, primaryOut->high);
        }
        ++primaryOut;
        do {
          const auto &group = geometry.groups.at(groupIndex++);
          value.triangleMap = group.triangleMap ? geometry.input->address + group.triangleMap : 0;
          value.traceIndices = geometry.input->address + group.indices;
          *out++ = value;
          ++next;
        } while (groupIndex < geometry.groups.size() && geometry.groups[groupIndex].surface == surface.surfaceIndex);
      }
    }

    Span unitSpan(uint32_t slot) const {
      const auto &surfaces = m_statics->units()[slot].surfaces;
      return {surfaces.data(), surfaces.size()};
    }

    // Takes the static set's changes: units gone, units to (re)build.
    void syncUnits(const Inputs &in, std::vector<uint32_t> &dirty) {
      auto &statics = *m_statics;
      const auto &units = statics.units();
      if (m_units.size() < units.size())
        m_units.resize(units.size());
      for (const auto &removed : statics.removed()) {
        forget(removed.slot);
        statics.record(removed.id, removed.index, in.serial, nullptr);
        m_layoutDirty = true;
      }
      for (const uint32_t slot : statics.rebuilt())
        if (units[slot].live)
          dirty.push_back(slot);
      // After reset(): every unit this table has not built.
      if (m_rescan) {
        for (const uint32_t slot : statics.order())
          if (!m_units[slot].built || m_units[slot].generation != units[slot].generation)
            dirty.push_back(slot);
        m_rescan = false;
      }
      // Trace order, as the rebuild path meets them.
      const auto less = [&](uint32_t a, uint32_t b) {
        return units[a].id != units[b].id ? units[a].id < units[b].id : units[a].index < units[b].index;
      };
      std::sort(dirty.begin(), dirty.end(), less);
      dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
      if (!dirty.empty() || statics.orderChanged())
        m_layoutDirty = true;
    }

    void forget(uint32_t slot) {
      if (slot >= m_units.size())
        return;
      auto &unit = m_units[slot];
      if (unit.geometry) {
        const auto found = m_geometryUnits.find(unit.geometry);
        if (found != m_geometryUnits.end()) {
          std::erase(found->second, slot);
          if (found->second.empty())
            m_geometryUnits.erase(found);
        }
      }
      if (unit.reused && !unit.hidden)
        m_unitsReuse -= unit.reuse;
      if (unit.placed && m_current && m_current->fixed && !m_torn)
        detach(slot);
      // What it held is freed over the next frames: a stretch of a world that
      // goes is a hundred thousand small pieces of memory.
      if (unit.built)
        m_left.push_back(std::move(unit));
      unit = {};
    }
    // A sixteenth of it a frame, or 512 units.
    void dropLeft() {
      const size_t count = std::min(m_left.size(), std::max<size_t>(512, m_left.size() / 16));
      m_left.erase(m_left.end() - count, m_left.end());
    }

    // The units in `changed`, whose views are the first ones: their tables are
    // written by the workers, the rest is done in order.
    void buildUnits(const Env &env, const Inputs &in, const std::vector<uint32_t> &changed) {
      for (size_t i = 0; i < changed.size(); ++i) {
        const uint32_t slot = changed[i];
        forget(slot);
        const auto &source = m_statics->units()[slot];
        auto &unit = m_units[slot];
        unit.generation = source.generation;
        unit.built = true;
        unit.traced = !source.singular;
        unit.hidden = m_statics->hidden(slot);
        unit.view = m_views[i];
        unit.geometry = unit.view->geometry.get();
        m_geometryUnits[unit.geometry].push_back(slot);
      }
      std::vector<std::shared_ptr<scene::StaticUnitState>> states(changed.size());
      constexpr size_t unitsPerTask = 32;
      in.workers.run((changed.size() + unitsPerTask - 1) / unitsPerTask, [&](size_t task) {
        for (size_t i = task * unitsPerTask; i < std::min(changed.size(), (task + 1) * unitsPerTask); ++i)
          states[i] = writeUnit(env, in, changed[i]);
      });
      for (size_t i = 0; i < changed.size(); ++i) {
        const uint32_t slot = changed[i];
        const auto &source = m_statics->units()[slot];
        auto &unit = m_units[slot];
        if (unit.traced) {
          m_statistics.staticRebuilt += unit.surfaces.size();
          ++m_statistics.rebuiltUnits;
          m_temporalPending.push_back(slot);
        }
        if (unit.reused) {
          m_unitsReuse += unit.hidden ? 0 : unit.reuse;
          m_statistics.reuseSurfaces += source.surfaces.size();
        }
        unit.state = states[i];
        m_statics->record(source.id, source.index, in.serial, std::move(states[i]));
      }
    }

    // One unit's tables, and what the rebuild path would stage into the
    // temporal history. On a worker: writes nothing but the unit.
    std::shared_ptr<scene::StaticUnitState> writeUnit(const Env &env, const Inputs &in, uint32_t slot) {
      const auto &source = m_statics->units()[slot];
      const Span instance{source.surfaces.data(), source.surfaces.size()};
      auto &unit = m_units[slot];
      const View &view = *unit.view;
      // Local materials, in first-use order, with placeholder slot fields.
      std::vector<uint16_t> surfaceMaterial;
      surfaceMaterial.reserve(instance.size());
      for (const auto &surface : instance) {
        const auto &material = surface.draw.material;
        size_t index = 0;
        while (index < unit.materials.size() && unit.materials[index] != material)
          ++index;
        if (index == unit.materials.size())
          unit.materials.push_back(material);
        surfaceMaterial.push_back(uint16_t(index));
        unit.flags |= surfaceFlags(surface.draw);
      }
      unit.flags.shadowBlended |= blendedShadows(instance);
      // Slot fields without descriptor numbers (layout() adds those): the
      // SHARC bytes take the material's decode fields.
      std::vector<MaterialSlots> local;
      local.reserve(unit.materials.size());
      for (const auto &material : unit.materials)
        local.push_back(values(*material));
      std::vector<const MaterialSlots *> slots;
      slots.reserve(instance.size());
      for (const auto index : surfaceMaterial)
        slots.push_back(&local[index]);
      unit.contentDigest = view.contentDigest;
      unit.surfaces.resize(groupCount(instance, view));
      unit.primary.resize(instance.size());
      unit.staticBytes.resize(staticInstanceBytes + staticSurfaceBytes * instance.size());
      FactorCache factor;
      fill(in, instance, view, source.id, slots.data(), unit.surfaces.data(), 0, unit.primary.data(), unit.input,
           unit.staticBytes.data(), nullptr, unit.scene, factor);
      const auto &geometry = *view.geometry;
      size_t groupIndex = 0;
      for (size_t s = 0; s < instance.size(); ++s) {
        do {
          unit.material.push_back(surfaceMaterial[s]);
          unit.source.push_back(uint16_t(s));
          ++groupIndex;
        } while (groupIndex < geometry.groups.size() &&
                 geometry.groups[groupIndex].surface == instance[s].draw.surfaceIndex);
      }
      std::shared_ptr<scene::StaticUnitState> state;
      if (unit.traced) {
        state = std::make_shared<scene::StaticUnitState>();
        state->surfaces.reserve(instance.size());
        for (const auto &surface : instance) {
          auto draw = surface.draw;
          draw.instanceId = source.id;
          state->surfaces.emplace_back(std::move(draw), surface.animationFrame);
          state->owners.push_back(env.owner(view, surface.draw.surfaceIndex));
          state->vertices.push_back(view.vertices.at(surface.draw.surfaceIndex)->address);
        }
      }
      if (in.pbrReuse && unit.traced) {
        unit.reuse = reuseHash(instance, view);
        unit.reused = true; // buildUnits() adds it
      }
      if (in.fixedPlaces && unit.traced)
        unit.staticHash = scene::fastHash(unit.staticBytes.data(), unit.staticBytes.size());
      return state;
    }

    // SCCR shell tracing: a displaced surface (its depths in relief[1..2]) on
    // a geometry that takes shell data is eligible (relief bit 17) and carries
    // the data's address once built. layout() keeps both only beside a relief
    // field slot, as the rebuild path's assign() leaves the depths.
    static void shellFields(const View &view, uint32_t surface, TraceSurface &value) {
      value.relief[0] &= ~(1u << 17);
      value.shell = 0;
      if constexpr (requires(bool eligible) { Env::shellAddress(view, surface, eligible); }) {
        bool eligible = false;
        const uint64_t address = Env::shellAddress(view, surface, eligible);
        if (eligible && (value.relief[1] | value.relief[2])) {
          value.relief[0] |= 1u << 17;
          value.shell = address;
        }
      }
    }

    // A compacted BLAS moved: the unit's TLAS input follows it. Shell data
    // built since the unit was: its surfaces take the address.
    void readdress(uint32_t slot) {
      const auto &units = m_statics->units();
      if (slot >= m_units.size() || slot >= units.size() || !units[slot].live || !m_units[slot].built ||
          m_units[slot].generation != units[slot].generation)
        return;
      auto &unit = m_units[slot];
      const auto address = unit.view->geometry->accel->address;
      const bool placed = unit.placed && m_current && m_current->fixed && !m_torn;
      bool shells = false;
      if (unit.input.geometry != address) {
        unit.input.geometry = address;
        if (placed) {
          // The address alone; the static TLAS is built again for it.
          m_current->inputs[indexOf(slot)].geometry = address;
          m_current->generation = ++m_generation;
        } else
          m_layoutDirty = true;
      }
      const auto &source = units[slot];
      for (size_t i = 0; i < unit.surfaces.size() && i < unit.source.size(); ++i) {
        auto &value = unit.surfaces[i];
        const uint32_t relief = value.relief[0];
        const uint64_t shell = value.shell;
        shellFields(*unit.view, source.surfaces[unit.source[i]].draw.surfaceIndex, value);
        shells |= value.relief[0] != relief || value.shell != shell;
      }
      if (shells && placed) {
        const auto &place = m_current->places[indexOf(slot)];
        if (!place.hidden)
          countShells(*m_current, place, -1);
        writePlace(*m_current, place);
        logWrite(place);
        if (!place.hidden)
          countShells(*m_current, place, 1);
      } else if (shells)
        m_layoutDirty = true;
    }

    // Temporal fields of units whose history may differ from what their
    // tables hold: (re)built units until their own state is committed, and
    // every unit after a committed frame traced without the set. Fields outside
    // the scene signature: the kept prefix is patched in place.
    void updateTemporal(const Inputs &in) {
      auto &statics = *m_statics;
      // A reset (a camera cut) leaves the units that stood still as they are:
      // no shader uses a last position in such a frame, and the next one has
      // the same as the one before. Clearing them wrote and copied the whole
      // table twice. (The digest has them.)
      const bool reset = in.history.reset();
      const bool steady = statics.hasCommitted() && !statics.committedAbsent() && !(reset && in.digest);
      const bool all = !steady || !m_temporalSteady;
      m_temporalSteady = steady;
      const auto &units = statics.units();
      const bool fixed = m_current && m_current->fixed;
      const bool patch = m_current && (fixed ? !m_torn : !m_layoutDirty);
      // Every unit after an event; otherwise only those still pending.
      std::vector<uint32_t> visit;
      if (all)
        visit = statics.order();
      else {
        std::sort(m_temporalPending.begin(), m_temporalPending.end());
        m_temporalPending.erase(std::unique(m_temporalPending.begin(), m_temporalPending.end()),
                                m_temporalPending.end());
        visit = std::move(m_temporalPending);
      }
      m_temporalPending.clear();
      // On the workers: each writes its units and their places in the list.
      struct Done {
        std::vector<uint32_t> changed, pending;
        uint64_t surfaces = 0;
      };
      constexpr size_t unitsPerTask = 128;
      std::vector<Done> done((visit.size() + unitsPerTask - 1) / unitsPerTask);
      const auto look = [&](uint32_t slot, Done &out) {
        if (slot >= m_units.size() || slot >= units.size() || !units[slot].live)
          return;
        auto &unit = m_units[slot];
        if (!unit.built || !unit.traced || unit.generation != units[slot].generation || (unit.temporalFinal && !all))
          return;
        const auto &source = units[slot];
        // (With fixed places, not one that was made again: patch() writes it.)
        TraceSurface *kept =
            patch && slot < m_current->first.size() && m_current->first[slot] != ~0u && (!fixed || unit.placed)
                ? m_current->surfaces.data() + m_current->first[slot]
                : nullptr;
        for (size_t i = 0; i < unit.surfaces.size(); ++i) {
          auto &value = unit.surfaces[i];
          temporal(in, source.surfaces[unit.source[i]].draw, source.id, value);
          if (kept &&
              (kept[i].previousVertices != value.previousVertices || kept[i].previousModel != value.previousModel)) {
            kept[i].previousVertices = value.previousVertices;
            kept[i].previousModel = value.previousModel;
            out.changed.push_back(m_current->first[slot] + uint32_t(i));
          }
        }
        out.surfaces += unit.surfaces.size();
        unit.temporalFinal =
            steady && !reset && unit.state && statics.committedState(source.id, source.index) == unit.state.get();
        if (!unit.temporalFinal)
          out.pending.push_back(slot);
      };
      in.workers.run(done.size(), [&](size_t task) {
        for (size_t i = task * unitsPerTask; i < std::min(visit.size(), (task + 1) * unitsPerTask); ++i)
          look(visit[i], done[task]);
      });
      for (const auto &part : done) {
        if (fixed)
          for (const uint32_t place : part.changed)
            m_surfaceLog.add(m_prefixVersion + 1, place, 1);
        m_prefixPatched |= !part.changed.empty();
        m_temporalPending.insert(m_temporalPending.end(), part.pending.begin(), part.pending.end());
        m_statistics.temporalSurfaces += part.surfaces;
      }
    }

    // A prefix that no signature holds, for a new layout.
    std::shared_ptr<Prefix> sparePrefix() {
      for (auto &candidate : m_pool)
        if (candidate.use_count() == 1)
          return candidate;
      return m_pool.emplace_back(std::make_shared<Prefix>());
    }

    // Lays the static prefix out from the units' tables, in trace order.
    void layout(Env &env, const Inputs &in) {
      auto &statics = *m_statics;
      auto next = sparePrefix();
      auto &p = *next;
      p.generation = ++m_generation;
      ++m_slotEpoch;
      p.surfaces.clear();
      p.primary.clear();
      p.inputs.clear();
      p.staticBytes.clear();
      p.instanceBytes.clear();
      p.materialBytes.clear();
      p.requests.clear();
      p.materials.clear();
      p.maps.clear();
      p.first.assign(m_units.size(), ~0u);
      p.flags = {};
      p.geometryDigest = seed;
      p.staticContent = 0;
      p.fixed = false;
      p.places.clear();
      p.primaryOrder.clear();
      // Serial: offsets, and material slots numbered by first use.
      m_placements.clear();
      m_placementSlots.clear();
      size_t surfaces = 0, primary = 0, bytes = 0;
      const uint64_t materialStart = ticks();
      for (const uint32_t slot : statics.order()) {
        const auto &unit = m_units[slot];
        if (!unit.traced || unit.hidden)
          continue;
        if (surfaces > 0xffffffu)
          env.tooManyObjects();
        m_placements.push_back({slot, surfaces, primary, bytes, m_placementSlots.size()});
        for (const auto &material : unit.materials) {
          auto [entry, first] = p.materials.try_emplace(material.get());
          if (first)
            entry->second = assign(
                material, {.requests = p.requests, .bytes = p.materialBytes, .maps = p.maps, .limit = in.textureLimit},
                env);
          m_placementSlots.push_back(&entry->second);
        }
        p.first[slot] = uint32_t(surfaces);
        surfaces += unit.surfaces.size();
        primary += unit.primary.size();
        bytes += unit.staticBytes.size();
        p.flags |= unit.flags;
        p.staticContent += unit.staticHash;
        if (in.digest)
          p.geometryDigest = scene::hashBytes(&unit.contentDigest, sizeof(unit.contentDigest), p.geometryDigest);
      }
      if (in.materialTicks)
        *in.materialTicks += ticks() - materialStart;
      p.instances = m_placements.size();
      p.surfaces.resize(surfaces);
      p.primary.resize(primary);
      p.inputs.resize(m_placements.size());
      p.staticBytes.resize(bytes);
      p.instanceBytes.resize(m_placements.size() * sceneInstanceBytes);
      // Parallel: each unit's tables with the frame's slots and offsets.
      constexpr size_t unitsPerTask = 256;
      in.workers.run((m_placements.size() + unitsPerTask - 1) / unitsPerTask, [&](size_t task) {
        const size_t last = std::min(m_placements.size(), (task + 1) * unitsPerTask);
        for (size_t i = task * unitsPerTask; i < last; ++i) {
          const auto &placement = m_placements[i];
          const auto &unit = m_units[placement.slot];
          const auto *slots = m_placementSlots.data() + placement.materials;
          TraceSurface *out = p.surfaces.data() + placement.surface;
          for (size_t s = 0; s < unit.surfaces.size(); ++s) {
            out[s] = withSlots(unit.surfaces[s], *slots[unit.material[s]]);
          }
          for (size_t d = 0; d < unit.primary.size(); ++d) {
            auto draw = unit.primary[d];
            draw.surfaceIndex += uint32_t(placement.surface);
            p.primary[placement.primary + d] = draw;
          }
          auto input = unit.input;
          input.customIndex = uint32_t(placement.surface);
          p.inputs[i] = input;
          std::memcpy(p.staticBytes.data() + placement.bytes, unit.staticBytes.data(), unit.staticBytes.size());
          std::memcpy(p.instanceBytes.data() + i * sceneInstanceBytes, unit.scene, sceneInstanceBytes);
        }
      });
      p.used = p.occupied = surfaces;
      m_statistics.prefixWrites += surfaces;
      m_statistics.assignedMaterials += p.materials.size();
      for (const uint32_t slot : statics.order())
        m_units[slot].placed = false;
      m_torn = false;
      m_gone.clear();
      m_releasing.clear();
      m_current = std::move(next);
      m_prefixPatched = true;
      ++m_statistics.relayouts;
    }

    // A unit's surface with its material's texture slots.
    static TraceSurface withSlots(TraceSurface value, const MaterialSlots &entry) {
      value.textureState[0] = entry.albedo;
      value.textureState[2] = entry.emissive;
      value.gradient[0] = entry.burn;
      std::copy_n(entry.pbr, 4, value.pbr);
      std::copy_n(entry.decode, 4, value.material);
      std::copy_n(entry.maps, 4, value.pbrTextures);
      std::copy_n(entry.emission, 4, value.emission);
      std::copy_n(entry.film, 4, value.film);
      std::copy_n(entry.filmMaps, 4, value.filmMaps);
      std::copy_n(entry.subsurface, 4, value.subsurface);
      std::copy_n(entry.subsurfaceColor, 4, value.subsurfaceColor);
      std::copy_n(entry.subsurfaceThin, 4, value.subsurfaceThin);
      std::copy_n(entry.subsurfaceMaps, 4, value.subsurfaceMaps);
      std::copy_n(entry.pbrScaleBias, 4, value.pbrScaleBias);
      std::copy_n(entry.pbrSurface, 4, value.pbrSurface);
      std::copy_n(entry.layers, 20, value.layers);
      const uint32_t shellBit = value.relief[0] & 1u << 17;
      std::copy_n(entry.relief, 4, value.relief);
      if (shellBit && (value.relief[0] & 0xffffu))
        value.relief[0] |= shellBit;
      else
        value.shell = 0;
      return value;
    }

    // ---- A prefix with fixed places (Inputs::fixedPlaces) ----

    // The prefix's record of a unit that is in it, found by its place.
    uint32_t indexOf(uint32_t slot) const {
      const auto &places = m_current->places;
      const auto found = std::lower_bound(places.begin(), places.end(), m_current->first[slot],
                                          [](const Place &place, uint32_t first) { return place.surface < first; });
      return uint32_t(found - places.begin());
    }
    static void countFlags(Prefix &p, const Flags &flags, int by) {
      const auto set = std::bit_cast<std::array<uint8_t, flagCount>>(flags);
      for (size_t i = 0; i < flagCount; ++i)
        p.flagUses[i] += set[i] ? uint32_t(by) : 0;
    }
    static void takeFlags(Prefix &p) {
      std::array<uint8_t, flagCount> set{};
      for (size_t i = 0; i < flagCount; ++i)
        set[i] = p.flagUses[i] != 0;
      p.flags = std::bit_cast<Flags>(set);
    }
    static void countShells(Prefix &p, const Place &place, int by) {
      const auto shells = shellsAt(p, place);
      p.shellSurfaces += uint32_t(by) * shells.first;
      p.shellReady += uint32_t(by) * shells.second;
    }
    static std::pair<uint32_t, uint32_t> shellsAt(const Prefix &p, const Place &place) {
      std::pair<uint32_t, uint32_t> count;
      for (uint32_t i = place.surface; i < place.end(); ++i)
        if (p.surfaces[i].relief[0] & 1u << 17) {
          ++count.first;
          count.second += p.surfaces[i].shell != 0;
        }
      return count;
    }
    // A unit's part of the scene's signature: what signature() takes of it
    // from a prefix without fixed places, with its materials' contents in
    // place of their texture slots.
    static uint64_t sceneHash(const Prefix &p, const Unit &unit) {
      uint64_t hash = scene::hashBytes(unit.scene, sizeof(unit.scene), seed);
      for (size_t s = 0; s < unit.surfaces.size(); ++s)
        hash = scene::hashBytes(&unit.surfaces[s], sceneSurfaceBytes, hash);
      for (const auto &material : unit.materials) {
        const uint64_t content = p.uses.find(material.get())->second.content;
        hash = scene::hashBytes(&content, sizeof(content), hash);
      }
      return hash;
    }
    // A unit's surfaces and primary draws at its place.
    void writePlace(Prefix &p, const Place &place) const {
      const auto &unit = m_units[place.slot];
      TraceSurface *out = p.surfaces.data() + place.surface;
      const MaterialSlots *entry = nullptr;
      for (size_t s = 0; s < unit.surfaces.size(); ++s) {
        if (!s || unit.material[s] != unit.material[s - 1])
          entry = &p.materials.find(unit.materials[unit.material[s]].get())->second;
        out[s] = withSlots(unit.surfaces[s], *entry);
      }
      for (size_t d = 0; d < unit.primary.size(); ++d) {
        auto draw = unit.primary[d];
        draw.surfaceIndex += place.surface;
        p.primary[place.surface + d] = draw;
      }
    }
    void logWrite(const Place &place) {
      m_surfaceLog.add(m_prefixVersion + 1, place.surface, place.surfaces);
      m_statistics.prefixWrites += place.surfaces;
      m_prefixPatched = true;
    }
    // The order of the draws, from a record on.
    static void orderPrimaries(Prefix &p, size_t from) {
      uint32_t first = from ? p.places[from - 1].primaryEnd() : 0;
      p.primaryOrder.resize(first);
      for (size_t i = from; i < p.places.size(); ++i) {
        auto &place = p.places[i];
        place.primaryFirst = first;
        first = place.primaryEnd();
        for (uint32_t d = 0; d < first - place.primaryFirst; ++d)
          p.primaryOrder.push_back(place.surface + d);
      }
    }

    // Units hidden or shown since the last frame. Their tables, surfaces and
    // texture slots stay as they are: only the counts and sums change, the
    // list of primary draws and the TLAS (whose inputs are marked). Those shown
    // that have no place, as they were hidden when all was laid out, are put
    // into `changed` for patch().
    void hideAndShow(const Inputs &in, std::vector<uint32_t> &changed) {
      const auto &statics = *m_statics;
      const auto &toggled = statics.toggled();
      if (toggled.empty())
        return;
      const bool placed = m_current && m_current->fixed && !m_torn;
      m_layoutDirty |= !placed;
      // On the workers: each writes its units and their records.
      struct Done {
        uint32_t instances = 0, shells = 0, ready = 0;
        uint64_t surfaces = 0, staticContent = 0, sceneContent = 0, reuse = 0;
        std::array<uint32_t, flagCount> flagUses{};
        size_t lowest = ~size_t(0);
        std::vector<uint32_t> arrivals;
      };
      constexpr size_t unitsPerTask = 256;
      std::vector<Done> done((toggled.size() + unitsPerTask - 1) / unitsPerTask);
      const auto look = [&](uint32_t slot, Done &out) {
        auto &unit = m_units[slot];
        if (!unit.built)
          return; // Gone.
        const bool hidden = statics.hidden(slot);
        if (unit.hidden != hidden) {
          unit.hidden = hidden;
          if (unit.reused)
            out.reuse += hidden ? 0 - unit.reuse : unit.reuse;
        }
        if (!placed || !unit.traced)
          return;
        if (!unit.placed) {
          // (One built in this frame is in `changed` already.)
          if (!hidden)
            out.arrivals.push_back(slot);
          return;
        }
        auto &p = *m_current;
        const uint32_t index = indexOf(slot);
        auto &place = p.places[index];
        if (place.hidden == hidden)
          return;
        place.hidden = p.inputs[index].hidden = hidden;
        const uint32_t by = hidden ? ~0u : 1u;
        out.lowest = std::min<size_t>(out.lowest, index);
        out.instances += by;
        out.surfaces += hidden ? 0 - uint64_t(place.surfaces) : place.surfaces;
        out.staticContent += hidden ? 0 - unit.staticHash : unit.staticHash;
        out.sceneContent += hidden ? 0 - unit.sceneHash : unit.sceneHash;
        const auto set = std::bit_cast<std::array<uint8_t, flagCount>>(unit.flags);
        for (size_t i = 0; i < flagCount; ++i)
          out.flagUses[i] += set[i] ? by : 0;
        if (unit.flags.displacement) {
          const auto shells = shellsAt(p, place);
          out.shells += by * shells.first;
          out.ready += by * shells.second;
        }
      };
      const auto task = [&](size_t i) {
        for (size_t t = i * unitsPerTask; t < std::min(toggled.size(), (i + 1) * unitsPerTask); ++t)
          look(toggled[t], done[i]);
      };
      if (done.size() > 1)
        in.workers.run(done.size(), task);
      else
        task(0);
      size_t lowest = ~size_t(0);
      const size_t before = changed.size();
      for (const auto &part : done) {
        m_unitsReuse += part.reuse;
        changed.insert(changed.end(), part.arrivals.begin(), part.arrivals.end());
        lowest = std::min(lowest, part.lowest);
        if (part.lowest == ~size_t(0))
          continue;
        auto &p = *m_current;
        p.instances += int32_t(part.instances);
        p.used += part.surfaces;
        p.staticContent += part.staticContent;
        p.sceneContent += part.sceneContent;
        p.shellSurfaces += part.shells;
        p.shellReady += part.ready;
        for (size_t i = 0; i < flagCount; ++i)
          p.flagUses[i] += part.flagUses[i];
      }
      if (lowest != ~size_t(0)) {
        takeFlags(*m_current);
        orderPrimaries(*m_current, lowest);
        m_current->generation = ++m_generation;
      }
      if (changed.size() == before)
        return;
      m_layoutDirty = true;
      // In trace order again, each once.
      const auto &units = statics.units();
      std::sort(changed.begin(), changed.end(), [&](uint32_t a, uint32_t b) {
        return units[a].id != units[b].id ? units[a].id < units[b].id : units[a].index < units[b].index;
      });
      changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    }

    // One more unit uses the material: at the first, it gets its texture slots.
    void acquire(Env &env, Prefix &p, const std::shared_ptr<scene::Material> &material, size_t limit) {
      auto &use = p.uses[material.get()];
      if (use.units++)
        return;
      ++m_slotEpoch;
      m_slotBytes.clear();
      p.materials[material.get()] = assign(material,
                                           {.requests = p.requests,
                                            .bytes = m_slotBytes,
                                            .maps = p.maps,
                                            .limit = limit,
                                            .free = &p.freeRequests,
                                            .taken = &use.slots,
                                            .shared = &use.maps},
                                           env);
      for (const uint32_t slot : use.slots)
        m_requestLog.add(m_prefixVersion + 1, slot, 1);
      for (const auto &key : use.maps)
        if (!p.mapUses[key]++)
          m_requestLog.add(m_prefixVersion + 1, p.maps.find(key)->second, 1);
      use.content = materialContent(env, material);
      ++m_statistics.assignedMaterials;
    }
    // Its bytes in the scene's signature as if it were a frame's only one:
    // the same whatever slots it has.
    uint64_t materialContent(Env &env, const std::shared_ptr<scene::Material> &material) const {
      std::vector<DescriptorRequest> requests;
      std::vector<uint8_t> bytes;
      std::map<MapKey, uint32_t> maps;
      assign(material, {.requests = requests, .bytes = bytes, .maps = maps, .limit = SIZE_MAX}, env);
      return scene::hashBytes(bytes.data(), bytes.size(), seed);
    }
    // One less: after the last, its slots are free.
    void release(Prefix &p, const std::shared_ptr<scene::Material> &material) {
      const auto found = p.uses.find(material.get());
      if (--found->second.units)
        return;
      ++m_slotEpoch;
      const auto drop = [&](uint32_t slot) {
        p.requests[slot] = {};
        p.freeRequests.insert(slot);
        m_requestLog.add(m_prefixVersion + 1, slot, 1);
      };
      for (const uint32_t slot : found->second.slots)
        drop(slot);
      for (const auto &key : found->second.maps)
        if (const auto uses = p.mapUses.find(key); !--uses->second) {
          const auto map = p.maps.find(key);
          drop(map->second);
          p.maps.erase(map);
          p.mapUses.erase(uses);
        }
      p.uses.erase(found);
      p.materials.erase(material.get());
    }

    // Takes a unit out of the prefix's sums; patch() takes it out of the rest.
    void detach(uint32_t slot) {
      auto &p = *m_current;
      auto &unit = m_units[slot];
      const uint32_t index = indexOf(slot);
      p.occupied -= unit.surfaces.size();
      if (!p.places[index].hidden) {
        countShells(p, p.places[index], -1);
        countFlags(p, unit.flags, -1);
        p.used -= unit.surfaces.size();
        --p.instances;
        p.staticContent -= unit.staticHash;
        p.sceneContent -= unit.sceneHash;
      }
      m_releasing.insert(m_releasing.end(), unit.materials.begin(), unit.materials.end());
      m_gone.push_back(index);
      unit.placed = false;
    }

    // Puts this frame's changes into the prefix: units gone (m_gone), and
    // `changed`, the ones built (in trace order); and goes on with spreading
    // the free entries. False when all must be laid out again: more texture
    // slots or surfaces than can be numbered.
    bool patch(Env &env, const Inputs &in, const std::vector<uint32_t> &changed) {
      auto &p = *m_current;
      constexpr uint32_t none = Place::none;
      p.first.resize(m_units.size(), none);
      std::sort(m_gone.begin(), m_gone.end());
      const auto before = [](uint64_t id, uint32_t sub, uint64_t otherId, uint32_t otherSub) {
        return id != otherId ? id < otherId : sub < otherSub;
      };
      // Clear what is gone. One built again keeps its record, and its place
      // unless it has grown.
      std::vector<Range> cleared;
      for (const uint32_t index : m_gone) {
        const auto &place = p.places[index];
        cleared.push_back({place.surface, place.surfaces});
        p.first[place.slot] = none;
      }
      std::vector<uint32_t> written, unplaced;          // records
      std::vector<std::pair<uint32_t, uint32_t>> added; // the record before which, unit slot
      std::vector<uint8_t> stays(m_gone.size(), 0);
      size_t lowest = p.places.size(); // the first record whose draws or place in the list differ
      bool inputs = false;
      size_t gone = 0;
      for (const uint32_t slot : changed) {
        auto &unit = m_units[slot];
        if (!unit.built || !unit.traced)
          continue;
        const auto &key = unit.input;
        while (gone < m_gone.size() && before(p.inputs[m_gone[gone]].id, p.inputs[m_gone[gone]].sub, key.id, key.sub))
          ++gone;
        if (gone < m_gone.size() && p.inputs[m_gone[gone]].id == key.id && p.inputs[m_gone[gone]].sub == key.sub) {
          const uint32_t index = m_gone[gone];
          auto &place = p.places[index];
          stays[gone++] = 1;
          if (place.primaries != unit.primary.size() || place.hidden != unit.hidden)
            lowest = std::min<size_t>(lowest, index);
          const bool fits = unit.surfaces.size() <= place.surfaces;
          place = {slot,
                   fits ? place.surface : none,
                   uint32_t(unit.surfaces.size()),
                   place.primaryFirst,
                   uint32_t(unit.primary.size()),
                   unit.hidden};
          written.push_back(index);
          if (!fits)
            unplaced.push_back(index);
          continue;
        }
        const auto next = std::lower_bound(
            p.inputs.begin(), p.inputs.end(), key,
            [&](const InstanceInput &a, const InstanceInput &b) { return before(a.id, a.sub, b.id, b.sub); });
        added.push_back({uint32_t(next - p.inputs.begin()), slot});
      }
      const bool lists = !added.empty() || std::find(stays.begin(), stays.end(), 0) != stays.end();
      if (lists) {
        // The records from the first difference on, in one pass.
        size_t from = added.empty() ? p.places.size() : added[0].first;
        for (size_t i = 0; i < m_gone.size(); ++i)
          if (!stays[i]) {
            from = std::min<size_t>(from, m_gone[i]);
            break;
          }
        m_splicePlaces.assign(p.places.begin() + from, p.places.end());
        m_spliceInputs.assign(p.inputs.begin() + from, p.inputs.end());
        p.places.resize(from);
        p.inputs.resize(from);
        std::vector<uint32_t> again; // `written` ones, in their new places
        size_t write = std::lower_bound(written.begin(), written.end(), uint32_t(from)) - written.begin();
        again.assign(written.begin(), written.begin() + write);
        unplaced.erase(std::lower_bound(unplaced.begin(), unplaced.end(), uint32_t(from)), unplaced.end());
        size_t next = 0, left = 0;
        for (size_t i = 0; i <= m_splicePlaces.size(); ++i) {
          const auto index = uint32_t(from + i);
          for (; next < added.size() && added[next].first == index; ++next) {
            const auto &unit = m_units[added[next].second];
            const auto at = uint32_t(p.places.size());
            again.push_back(at);
            unplaced.push_back(at);
            p.places.push_back({added[next].second, none, uint32_t(unit.surfaces.size()), 0,
                                uint32_t(unit.primary.size()), unit.hidden});
            p.inputs.push_back(unit.input);
          }
          if (i == m_splicePlaces.size())
            break;
          while (left < m_gone.size() && m_gone[left] < index)
            ++left;
          if (left < m_gone.size() && m_gone[left] == index && !stays[left])
            continue;
          const auto at = uint32_t(p.places.size());
          if (write < written.size() && written[write] == index) {
            again.push_back(at);
            if (m_splicePlaces[i].surface == none)
              unplaced.push_back(at);
            ++write;
          }
          p.places.push_back(m_splicePlaces[i]);
          p.inputs.push_back(m_spliceInputs[i]);
        }
        m_statistics.shiftedInstances += p.places.size() - from;
        written = std::move(again);
        lowest = std::min(lowest, from);
        inputs = true;
      }
      size_t size = p.surfaces.size(), used = p.occupied;
      for (const uint32_t index : written)
        used += p.places[index].surfaces;
      std::vector<places::Moved> moved;
      size_t arriving = 0;
      for (const uint32_t index : unplaced)
        arriving += p.places[index].surfaces;
      if (places::fit(p.places, unplaced, size, moved)) {
        places::begin(p.sweep, size, used, 0xffffffu);
        places::advance(p.sweep, p.places, size, places::pace(arriving, in.sweepPace), moved);
        places::settle(moved);
      } else {
        // No room left near one of them: all move, in place.
        places::settle(moved);
        std::vector<uint32_t> before(p.places.size());
        for (size_t i = 0; i < before.size(); ++i)
          before[i] = p.places[i].surface;
        for (const auto &move : moved)
          before[move.index] = move.before;
        size = places::layOut(p.places, true);
        moved.clear();
        for (size_t i = 0; i < before.size(); ++i)
          if (before[i] != p.places[i].surface)
            moved.push_back({uint32_t(i), before[i]});
        p.sweep = {};
      }
      if (size > 0xffffffu)
        return false;
      // The new ones' materials first: what the old ones shared with them stays.
      for (const uint32_t index : written)
        for (const auto &material : m_units[p.places[index].slot].materials)
          acquire(env, p, material, SIZE_MAX);
      for (const auto &material : m_releasing)
        release(p, material);
      m_releasing.clear();
      while (!p.freeRequests.empty() && *p.freeRequests.rbegin() + 1 == p.requests.size()) {
        p.freeRequests.erase(std::prev(p.freeRequests.end()));
        p.requests.pop_back();
      }
      if (p.requests.size() > in.textureLimit)
        return false;
      if (size > p.surfaces.size()) {
        // (Not in the log: nothing refers to a free entry, whatever a frame
        // slot's copy has there.)
        p.surfaces.resize(size);
        p.primary.resize(size);
      }
      std::vector<uint32_t> writes = written;
      for (const auto &move : moved) {
        lowest = std::min<size_t>(lowest, move.index);
        writes.push_back(move.index);
        const auto &place = p.places[move.index];
        if (move.before == none)
          continue;
        m_statistics.movedSurfaces += place.surfaces;
        // (One built again too: its old range, longer or as long, is there already.)
        if (!std::binary_search(written.begin(), written.end(), move.index))
          cleared.push_back({move.before, place.surfaces});
      }
      for (const Range range : cleared) {
        std::fill_n(p.surfaces.begin() + range.first, range.count, TraceSurface{});
        std::fill_n(p.primary.begin() + range.first, range.count, PrimaryDraw{});
        m_surfaceLog.add(m_prefixVersion + 1, range.first, range.count);
      }
      if (size < p.surfaces.size()) {
        // (The moving surfaces follow lower down.)
        p.surfaces.resize(size);
        p.primary.resize(size);
        m_prefixPatched = true;
      }
      std::sort(writes.begin(), writes.end());
      writes.erase(std::unique(writes.begin(), writes.end()), writes.end());
      constexpr size_t placesPerTask = 64;
      const auto write = [&](size_t task) {
        const size_t last = std::min(writes.size(), (task + 1) * placesPerTask);
        for (size_t i = task * placesPerTask; i < last; ++i)
          writePlace(p, p.places[writes[i]]);
      };
      const size_t tasks = (writes.size() + placesPerTask - 1) / placesPerTask;
      if (tasks > 1)
        in.workers.run(tasks, write);
      else if (tasks)
        write(0);
      for (const uint32_t index : writes) {
        const auto &place = p.places[index];
        p.first[place.slot] = place.surface;
        auto input = m_units[place.slot].input;
        input.customIndex = place.surface;
        input.hidden = place.hidden;
        inputs |= !(p.inputs[index] == input);
        p.inputs[index] = input;
        logWrite(place);
      }
      for (const uint32_t index : written) {
        const auto &place = p.places[index];
        auto &unit = m_units[place.slot];
        unit.sceneHash = sceneHash(p, unit);
        unit.placed = true;
        if (place.hidden)
          continue;
        ++p.instances;
        p.used += place.surfaces;
        p.sceneContent += unit.sceneHash;
        p.staticContent += unit.staticHash;
        countFlags(p, unit.flags, 1);
        countShells(p, place, 1);
      }
      if (lowest < p.places.size())
        orderPrimaries(p, lowest);
      else if (lists)
        p.primaryOrder.resize(p.places.empty() ? 0 : p.places.back().primaryEnd());
      p.occupied = used;
      takeFlags(p);
      if (inputs)
        p.generation = ++m_generation;
      m_gone.clear();
      m_prefixPatched = true;
      return true;
    }

    // The memory for the list's next step up, made and touched for the first
    // time on a thread of its own: tens of megabytes, which took the frame of
    // the step 15 ms. The list moves there as soon as it is ready, so that the
    // step finds it.
    void makeRoom(const Inputs &in) {
      auto &p = *m_current;
      const size_t size = p.surfaces.size(), wanted = places::ahead(size);
      if (p.surfaces.capacity() >= wanted && p.primary.capacity() >= wanted)
        return;
      if (!m_room.valid()) {
        m_room = std::async(std::launch::async, [entries = wanted + wanted / 8] {
          Room room;
          try {
            room.surfaces.resize(entries);
            room.primary.resize(entries);
          } catch (const std::bad_alloc &) {
            return Room{}; // The step finds its memory itself, then.
          }
          return room;
        });
        return;
      }
      if (m_room.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
      Room room = m_room.get();
      if (room.surfaces.size() < wanted)
        return; // The list has outgrown it (or it was the old one going, below).
      constexpr size_t entriesPerTask = 4096;
      in.workers.run((size + entriesPerTask - 1) / entriesPerTask, [&](size_t task) {
        const size_t first = task * entriesPerTask, count = std::min(entriesPerTask, size - first);
        std::copy_n(p.surfaces.begin() + first, count, room.surfaces.begin() + first);
        std::copy_n(p.primary.begin() + first, count, room.primary.begin() + first);
      });
      room.surfaces.resize(size);
      room.primary.resize(size);
      p.surfaces.swap(room.surfaces);
      p.primary.swap(room.primary);
      // (Giving the old one back takes milliseconds too.)
      m_room = std::async(std::launch::async, [old = std::move(room)]() mutable {
        old = {};
        return Room{};
      });
    }

    // Lays all of it out, with room between the units so that few move for the
    // next new one.
    void layoutFixed(Env &env, const Inputs &in) {
      auto next = sparePrefix();
      auto &p = *next;
      // (Its memory is used again: tens of megabytes.)
      auto surfaces = std::move(p.surfaces);
      auto primary = std::move(p.primary);
      p = {};
      p.surfaces = std::move(surfaces);
      p.primary = std::move(primary);
      p.fixed = true;
      p.generation = ++m_generation;
      p.first.assign(m_units.size(), Place::none);
      const uint64_t materialStart = ticks();
      for (const uint32_t slot : m_statics->order()) {
        const auto &unit = m_units[slot];
        if (!unit.traced || unit.hidden)
          continue; // (Without what is hidden: that is what gives texture slots back.)
        for (const auto &material : unit.materials)
          acquire(env, p, material, in.textureLimit);
        p.places.push_back({slot, Place::none, uint32_t(unit.surfaces.size()), 0, uint32_t(unit.primary.size())});
        p.used += unit.surfaces.size();
        countFlags(p, unit.flags, 1);
      }
      if (in.materialTicks)
        *in.materialTicks += ticks() - materialStart;
      size_t size = places::layOut(p.places, true);
      if (size > 0xffffffu)
        size = places::layOut(p.places, false);
      if (!p.places.empty() && p.places.back().surface > 0xffffffu)
        env.tooManyObjects();
      if (size > p.surfaces.capacity()) {
        // (Not a copy of what is there. The next step's room: makeRoom().)
        p.surfaces = {};
        p.primary = {};
      }
      p.surfaces.resize(size);
      p.primary.resize(size);
      p.inputs.resize(p.places.size());
      constexpr size_t unitsPerTask = 256;
      in.workers.run((p.places.size() + unitsPerTask - 1) / unitsPerTask, [&](size_t task) {
        const size_t last = std::min(p.places.size(), (task + 1) * unitsPerTask);
        for (size_t i = task * unitsPerTask; i < last; ++i) {
          const auto &place = p.places[i];
          auto &unit = m_units[place.slot];
          writePlace(p, place);
          std::fill_n(p.primary.begin() + place.surface + place.primaries, place.surfaces - place.primaries,
                      PrimaryDraw{});
          const size_t next = i + 1 < p.places.size() ? p.places[i + 1].surface : size;
          std::fill(p.surfaces.begin() + place.end(), p.surfaces.begin() + next, TraceSurface{});
          std::fill(p.primary.begin() + place.end(), p.primary.begin() + next, PrimaryDraw{});
          p.first[place.slot] = place.surface;
          p.inputs[i] = unit.input;
          p.inputs[i].customIndex = place.surface;
          unit.staticHash = scene::fastHash(unit.staticBytes.data(), unit.staticBytes.size());
          unit.sceneHash = sceneHash(p, unit);
        }
      });
      // (From here on nothing gives up: buildTail() comes here too.)
      for (const uint32_t slot : m_statics->order())
        m_units[slot].placed = false;
      for (const auto &place : p.places) {
        auto &unit = m_units[place.slot];
        unit.placed = true;
        p.staticContent += unit.staticHash;
        p.sceneContent += unit.sceneHash;
        countShells(p, place, 1);
      }
      orderPrimaries(p, 0);
      takeFlags(p);
      p.instances = p.places.size();
      p.occupied = p.used;
      m_statistics.prefixWrites += p.used;
      m_current = std::move(next);
      m_torn = false;
      m_gone.clear();
      m_releasing.clear();
      m_prefixPatched = true;
      m_surfaceLog.restart(m_prefixVersion + 1);
      m_requestLog.restart(m_prefixVersion + 1);
      ++m_statistics.relayouts;
    }

    // validate() for it: each unit's records written from scratch, with the
    // slots its materials keep; the slots against what assign() asks for; and
    // the sums and counts, and that nothing is left in what is free.
    std::string validateFixed(Env &env, const Inputs &in) const {
      const auto &p = *m_current;
      auto at = [](const char *what, size_t index) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s %zu differs", what, index);
        return std::string(text);
      };
      std::vector<Span> spans;
      std::vector<uint32_t> order;
      for (const uint32_t slot : m_statics->order())
        if (!m_statics->units()[slot].singular) {
          if (m_units[slot].hidden != m_statics->hidden(slot))
            return "a unit is hidden here or there only";
          if (m_units[slot].hidden && !m_units[slot].placed)
            continue; // It gets a place when it is shown.
          order.push_back(slot);
          spans.push_back(unitSpan(slot));
        }
      std::vector<const View *> views;
      if (!env.findViews(spans, views))
        return "a static unit's view needs work";
      if (order.size() != p.places.size() || p.inputs.size() != order.size())
        return "instance count differs";
      if (p.primary.size() != p.surfaces.size())
        return "primary draw table differs";
      Prefix sums;
      std::unordered_map<const scene::Material *, uint32_t> users;
      const TraceSurface empty{};
      FactorCache factor;
      size_t end = 0, draws = 0;
      const auto freeFrom = [&](size_t first, size_t last) {
        for (; first < last; ++first)
          if (std::memcmp(&p.surfaces[first], &empty, sizeof(empty)))
            return false;
        return true;
      };
      for (size_t i = 0; i < order.size(); ++i) {
        const auto &place = p.places[i];
        const auto &unit = m_units[order[i]];
        if (place.slot != order[i] || p.first[order[i]] != place.surface || !unit.placed || place.surface < end ||
            place.end() > p.surfaces.size() || indexOf(order[i]) != i || place.hidden != unit.hidden)
          return at("place", i);
        if (!freeFrom(end, place.surface))
          return at("free surface before instance", i);
        end = place.end();
        std::vector<const MaterialSlots *> slots;
        std::vector<const scene::Material *> distinct;
        for (const auto &surface : spans[i]) {
          const auto *material = surface.draw.material.get();
          const auto found = p.materials.find(material);
          if (found == p.materials.end())
            return at("material of instance", i);
          slots.push_back(&found->second);
          if (std::find(distinct.begin(), distinct.end(), material) == distinct.end()) {
            distinct.push_back(material);
            ++users[material];
          }
        }
        std::vector<TraceSurface> surfaces(groupCount(spans[i], *views[i]));
        std::vector<PrimaryDraw> primary(spans[i].size());
        std::vector<uint8_t> staticBytes(staticInstanceBytes + staticSurfaceBytes * spans[i].size());
        uint8_t scene[sceneInstanceBytes];
        InstanceInput input;
        fill(in, spans[i], *views[i], spans[i][0].draw.instanceId, slots.data(), surfaces.data(), place.surface,
             primary.data(), input, staticBytes.data(), nullptr, scene, factor);
        if (surfaces.size() != place.surfaces || primary.size() != place.primaries)
          return at("size of instance", i);
        for (size_t s = 0; s < surfaces.size(); ++s) {
          surfaces[s].textureState[3] = 0; // as updateTemporal() leaves it
          if (in.history.reset() && unit.temporalFinal) {
            // (updateTemporal(): still where it stood.)
            surfaces[s].previousVertices = surfaces[s].vertices;
            surfaces[s].previousModel = surfaces[s].model;
          }
          if (std::memcmp(&surfaces[s], &p.surfaces[place.surface + s], sizeof(TraceSurface)))
            return at("surface", place.surface + s);
        }
        for (size_t d = 0; d < primary.size(); ++d, draws += !place.hidden) {
          if (!place.hidden && (place.primaryFirst + d != draws || draws >= p.primaryOrder.size() ||
                                p.primaryOrder[draws] != place.surface + d))
            return at("order of primary draw", draws);
          const auto &a = primary[d], &b = p.primary[place.surface + d];
          if (a.model != b.model || a.surfaceIndex != b.surfaceIndex || a.count != b.count || a.blended != b.blended ||
              a.viewModel != b.viewModel || a.reflectionOnly != b.reflectionOnly || a.backdrop != b.backdrop ||
              a.bounded != b.bounded || a.solid != b.solid || !std::equal(a.low, a.low + 3, b.low) ||
              !std::equal(a.high, a.high + 3, b.high))
            return at("primary draw", draws);
        }
        input.hidden = place.hidden;
        if (!(input == p.inputs[i]))
          return at("TLAS input", i);
        if (unit.staticHash != scene::fastHash(staticBytes.data(), staticBytes.size()))
          return at("SHARC static geometry", i);
        if (unit.sceneHash != sceneHash(p, unit) || std::memcmp(scene, unit.scene, sizeof(scene)))
          return at("scene signature", i);
        sums.occupied += surfaces.size();
        if (place.hidden)
          continue;
        ++sums.instances;
        const auto shells = shellsAt(p, place);
        sums.shellSurfaces += shells.first;
        sums.shellReady += shells.second;
        sums.staticContent += unit.staticHash;
        sums.sceneContent += unit.sceneHash;
        sums.used += surfaces.size();
        Flags flags;
        for (const auto &surface : spans[i])
          flags |= surfaceFlags(surface.draw);
        flags.shadowBlended |= blendedShadows(spans[i]);
        countFlags(sums, flags, 1);
      }
      if (!freeFrom(end, p.surfaces.size()))
        return "a free surface at the end is not empty";
      if (draws != p.primaryOrder.size())
        return "primary draw count differs";
      takeFlags(sums);
      if (sums.staticContent != p.staticContent || sums.sceneContent != p.sceneContent)
        return "content sums differ";
      if (sums.used != p.used || sums.occupied != p.occupied || sums.instances != p.instances ||
          sums.shellSurfaces != p.shellSurfaces || sums.shellReady != p.shellReady)
        return "surface counts differ";
      if (sums.flagUses != p.flagUses || !(sums.flags == p.flags))
        return "surface flags differ";
      // Texture slots: each has one owner (a material, the map list or the
      // free list) and holds what that owner asks for.
      if (users.size() != p.uses.size() || users.size() != p.materials.size())
        return "material count differs";
      std::vector<uint8_t> owners(p.requests.size(), 0);
      std::map<MapKey, uint32_t> mapUses;
      for (const auto &[material, use] : p.uses) {
        if (users[material] != use.units)
          return "a material's user count differs";
        if (use.slots.empty() || use.slots[0] >= p.requests.size())
          return "a material without a texture slot";
        const auto source = p.requests[use.slots[0]].material;
        if (source.get() != material)
          return "a material's texture slot is another's";
        // Asked for again with its own slots free and the shared maps known.
        auto requests = p.requests;
        auto maps = p.maps;
        std::vector<uint8_t> bytes;
        std::set<uint32_t> free(use.slots.begin(), use.slots.end());
        std::vector<uint32_t> taken;
        std::vector<MapKey> shared;
        const auto entry = assign(source,
                                  {.requests = requests,
                                   .bytes = bytes,
                                   .maps = maps,
                                   .limit = SIZE_MAX,
                                   .free = &free,
                                   .taken = &taken,
                                   .shared = &shared},
                                  env);
        if (taken != use.slots || shared != use.maps || maps != p.maps || requests != p.requests ||
            use.content != materialContent(env, source))
          return "texture descriptors differ";
        const auto &kept = p.materials.find(material)->second;
        const TraceSurface a = withSlots({}, entry), b = withSlots({}, kept);
        if (std::memcmp(&a, &b, sizeof(a)))
          return "a material's fields differ";
        for (const uint32_t slot : use.slots)
          ++owners[slot];
        for (const auto &key : use.maps)
          ++mapUses[key];
      }
      if (mapUses != p.mapUses || p.maps.size() != mapUses.size())
        return "map user counts differ";
      for (const auto &[key, slot] : p.maps) {
        const auto &request = p.requests[slot];
        ++owners[slot];
        if (request.kind != DescriptorRequest::Map || !request.material ||
            key != MapKey{request.texture->get(), request.material->filter, request.material->wrapU,
                          request.material->wrapV})
          return "a map's texture slot differs";
      }
      for (const uint32_t slot : p.freeRequests) {
        ++owners[slot];
        if (p.requests[slot].material)
          return "a free texture slot is not empty";
      }
      if (std::any_of(owners.begin(), owners.end(), [](uint8_t count) { return count != 1; }))
        return "a texture slot without one owner";
      return {};
    }

    // pbrLocalReuse's signature is a sum over the instances (their hashes hold
    // their ids), so that a changed unit costs its own part only. Units built
    // while nobody asked for it are caught up with once.
    void addReuse(uint32_t slot) {
      auto &unit = m_units[slot];
      if (!unit.traced || unit.reused)
        return;
      const auto &surfaces = m_statics->units()[slot].surfaces;
      unit.reuse = reuseHash(Span{surfaces.data(), surfaces.size()}, *unit.view);
      unit.reused = true;
      m_unitsReuse += unit.hidden ? 0 : unit.reuse;
      m_statistics.reuseSurfaces += surfaces.size();
    }
    void updateReuse(bool wanted) {
      if (wanted && !m_reuseKnown)
        for (const uint32_t slot : m_statics->order())
          addReuse(slot);
      m_reuseKnown = wanted;
    }
    static uint64_t reuseHash(Span instance, const View &view) {
      uint64_t hash = seed;
      for (const auto &surface : instance)
        hash = reuseHash(surface, view, hash);
      return hash;
    }
    static uint64_t reuseHash(const scene::TraceFrame::Surface &preparedSurface, const View &view, uint64_t hash) {
      const auto &surface = preparedSurface.draw;
      const uint64_t debugKey[] = {surface.instanceId, surface.instanceIndex, surface.surfaceIndex};
      const uint64_t values[] = {view.fingerprint, scene::hashBytes(debugKey, sizeof(debugKey)),
                                 scene::TemporalHistory::materialSignature(surface), preparedSurface.animationFrame};
      hash = scene::hashBytes(values, sizeof(values), hash);
      return scene::hashBytes(surface.model.data(), sizeof(surface.model), hash);
    }

    // The tail's materials after the first `keep` lose their slots.
    void dropTail(size_t keep) {
      const size_t requests = keep ? m_tailOrder[keep - 1].requests : 0;
      for (size_t i = keep; i < m_tailOrder.size(); ++i)
        m_tailMaterials.erase(m_tailOrder[i].material);
      m_tailOrder.resize(keep);
      m_tail.requests.resize(requests);
      m_tail.materialBytes.resize(keep ? m_tailOrder[keep - 1].bytes : 0);
      std::erase_if(m_tailMaps, [&](const auto &map) { return map.second >= m_tailKey.base + requests; });
    }

    // The frame's own instances, continuing the prefix's tables. Without a
    // prefix this is the whole rebuild path.
    void buildTail(Env &env, const Inputs &in) {
      auto &prepared = in.frame;
      auto &t = m_tail;
      const Prefix *p = m_current.get();
      t.surfaces.clear();
      t.primary.clear();
      t.inputs[0].clear();
      t.inputs[1].clear();
      t.staticBytes.clear();
      t.dynamicBytes.clear();
      t.instanceBytes.clear();
      m_tailStaticContent = 0;
      m_flags = p ? p->flags : Flags{};
      m_geometryDigest = p ? p->geometryDigest : seed;
      const size_t count = prepared.instances.size();
      m_tailInstances = count;
      // (Free slots of the prefix must not cost the frame its last ones.)
      // (Nor those of what is hidden.)
      const bool packable = p && p->fixed && (!p->freeRequests.empty() || p->occupied != p->used);
      // Materials are numbered by their first use. As long as they come in the
      // last frame's order, and the prefix has the slots it had, theirs stand
      // (known: how many of them this frame has met).
      const TailKey key{p, p ? p->requests.size() : 0, packable ? SIZE_MAX : size_t(in.textureLimit), m_slotEpoch};
      // (Of those kept, without what is not a material's: wounds, one given up
      // halfway.)
      dropTail(key == m_tailKey ? m_tailOrder.size() : 0);
      m_tailKey = key;
      size_t known = 0;
      m_woundBytes.clear();
      const SlotWriter writer{.requests = t.requests,
                              .bytes = t.materialBytes,
                              .maps = m_tailMaps,
                              .base = p ? p->requests.size() : 0,
                              .limit = packable ? SIZE_MAX : in.textureLimit,
                              .prefixMaps = p ? &p->maps : nullptr};
      // Serial, draw order: material slots, numbered by first use.
      size_t preparedSurfaces = 0;
      for (size_t index = 0; index < count; ++index)
        preparedSurfaces += prepared.instances[index].size();
      m_surfaceSlots.resize(preparedSurfaces);
      m_woundSlots.resize(count);
      const uint64_t materialStart = ticks();
      const auto slotsOf = [&](const std::shared_ptr<scene::Material> &material) -> const MaterialSlots * {
        const auto found = m_tailMaterials.find(material.get());
        if (found != m_tailMaterials.end() && found->second.order <= known) {
          known += found->second.order == known;
          return &found->second.slots;
        }
        if (known < m_tailOrder.size())
          dropTail(known);
        const auto slots = assign(material, writer, env);
        m_tailOrder.push_back({material.get(), t.requests.size(), t.materialBytes.size()});
        ++m_statistics.tailMaterials;
        return &m_tailMaterials.insert_or_assign(material.get(), TailSlots{slots, known++}).first->second.slots;
      };
      for (size_t index = 0, slot = 0; index < count; ++index) {
        const auto instance = prepared.instances[index];
        if (p && instance[0].draw.classification == 0)
          throw std::logic_error("A static instance outside the static set follows its prefix");
        for (const auto &preparedSurface : instance) {
          const auto &surface = preparedSurface.draw;
          const MaterialSlots *entry = nullptr;
          if (p)
            if (const auto found = p->materials.find(surface.material.get()); found != p->materials.end())
              entry = &found->second;
          m_surfaceSlots[slot++] = entry ? entry : slotsOf(surface.material);
        }
        // remixapi_InstanceInfoWoundCutEXT: the cut texture's slot (its
        // sampler material's albedo) and its parameters in the signature.
        m_woundSlots[index] = 0;
        if (const auto &wound = instance[0].draw.wound) {
          m_woundSlots[index] = slotsOf(wound->sampler)->albedo;
          const auto *bytes = reinterpret_cast<const uint8_t *>(wound->ellipsoids);
          m_woundBytes.insert(m_woundBytes.end(), bytes, bytes + sizeof(wound->ellipsoids));
          const float scalars[] = {wound->mappingScale, wound->secondBlend, wound->threshold};
          bytes = reinterpret_cast<const uint8_t *>(scalars);
          m_woundBytes.insert(m_woundBytes.end(), bytes, bytes + sizeof(scalars));
          for (const float *values :
               {wound->projectionScale, wound->projectionBias, wound->cutScaleBias[0], wound->cutScaleBias[1]}) {
            bytes = reinterpret_cast<const uint8_t *>(values);
            m_woundBytes.insert(m_woundBytes.end(), bytes, bytes + 4 * sizeof(float));
          }
        }
      }
      if (known < m_tailOrder.size())
        dropTail(known);
      t.materialBytes.insert(t.materialBytes.end(), m_woundBytes.begin(), m_woundBytes.end());
      if (in.materialTicks)
        *in.materialTicks += ticks() - materialStart;
      if (packable && writer.base + t.requests.size() > in.textureLimit) {
        layoutFixed(env, in);
        m_prefixVersion += std::exchange(m_prefixPatched, false);
        return buildTail(env, in);
      }
      // Serial, draw order: every instance's ranges.
      const size_t surfaceBase = p ? p->surfaces.size() : 0, primaryBase = p ? p->primary.size() : 0;
      m_layouts.resize(count);
      size_t surfaceCount = surfaceBase, primaryCount = primaryBase, inputCount[2] = {}, staticBytes = 0,
             dynamicBytes = 0, recordCount = 0, woundVertices = 0;
      for (size_t index = 0, slot = 0; index < count; ++index) {
        const auto instance = prepared.instances[index];
        const auto &draw = instance[0].draw;
        const auto &view = *m_tailViews[index];
        if (in.digest)
          m_geometryDigest = scene::hashBytes(&view.contentDigest, sizeof(view.contentDigest), m_geometryDigest);
        if (surfaceCount > 0xffffffu)
          env.tooManyObjects();
        m_layouts[index] = {surfaceCount, primaryCount, inputCount[draw.classification]++,
                            staticBytes,  dynamicBytes, slot,
                            recordCount,  woundVertices};
        if (draw.wound) {
          recordCount += instance.size();
          for (const auto &preparedSurface : instance)
            woundVertices += preparedSurface.draw.surface->vertices.size();
        }
        surfaceCount += groupCount(instance, view);
        primaryCount += instance.size();
        slot += instance.size();
        if (draw.classification == 0)
          staticBytes += staticInstanceBytes + staticSurfaceBytes * instance.size();
        else
          dynamicBytes += dynamicInstanceBytes;
      }
      // Wound records follow the frame's surfaces.
      if (surfaceCount + recordCount > 0xffffffu)
        env.tooManyObjects();
      const size_t recordBase = surfaceCount;
      if (woundVertices > 0xffffffffu)
        env.tooManyObjects();
      m_records = {recordBase, recordCount};
      m_woundVertices = woundVertices;
      t.surfaces.resize(surfaceCount + recordCount - surfaceBase);
      t.primary.resize(primaryCount - primaryBase);
      t.inputs[0].resize(inputCount[0]);
      t.inputs[1].resize(inputCount[1]);
      t.staticBytes.resize(staticBytes);
      t.dynamicBytes.resize(dynamicBytes);
      t.instanceBytes.resize(sceneInstanceBytes * count);
      m_tailStaticHashes.assign(in.fixedPlaces ? inputCount[0] : 0, 0);
      // Parallel: each instance fills its own ranges. History and previous
      // vertices are only read here; staging follows.
      constexpr size_t instancesPerTask = 64;
      const size_t tasks = (count + instancesPerTask - 1) / instancesPerTask;
      m_taskFlags.assign(tasks, {});
      m_taskReuse.assign(tasks, 0);
      in.workers.run(tasks, [&](size_t task) {
        FactorCache factor;
        const size_t last = std::min(count, (task + 1) * instancesPerTask);
        for (size_t index = task * instancesPerTask; index < last; ++index) {
          const auto instance = prepared.instances[index];
          const auto &draw = instance[0].draw;
          auto &layout = m_layouts[index];
          m_taskFlags[task].shadowBlended |= blendedShadows(instance);
          for (const auto &surface : instance)
            m_taskFlags[task] |= surfaceFlags(surface.draw);
          if (in.pbrReuse)
            m_taskReuse[task] += reuseHash(instance, *m_tailViews[index]);
          // Frame-local identities never gain history (all surfaces share the id).
          const uint64_t temporalId = prepared.persistentIds.count(draw.instanceId) ? draw.instanceId : 0;
          layout.temporalId = temporalId;
          fill(in, instance, *m_tailViews[index], temporalId, m_surfaceSlots.data() + layout.slot,
               t.surfaces.data() + (layout.surface - surfaceBase), layout.surface,
               t.primary.data() + (layout.primary - primaryBase), t.inputs[draw.classification][layout.input],
               t.staticBytes.data() + layout.staticOffset, t.dynamicBytes.data() + layout.dynamicOffset,
               t.instanceBytes.data() + sceneInstanceBytes * index, factor,
               t.surfaces.data() + (recordBase + layout.record - surfaceBase), recordBase + layout.record,
               m_woundSlots[index], layout.woundVertex);
          if (in.fixedPlaces && draw.classification == 0)
            m_tailStaticHashes[layout.input] = scene::fastHash(
                t.staticBytes.data() + layout.staticOffset, staticInstanceBytes + staticSurfaceBytes * instance.size());
        }
      });
      for (const uint64_t hash : m_tailStaticHashes)
        m_tailStaticContent += hash;
      for (const auto &flags : m_taskFlags)
        m_flags |= flags;
      // Previous-vertex and history staging, beside each other: two tables,
      // each filled in order. Consumes the prepared draws: each surface moves
      // into the temporal history, which changes neither its instanceIndex nor
      // its surfaceIndex, all that the other one reads of it.
      const uint64_t stageStart = ticks();
      m_reuseSignature = seed;
      if (in.pbrReuse && p)
        m_reuseSignature += m_unitsReuse;
      for (const uint64_t reuse : m_taskReuse)
        m_reuseSignature += reuse;
      if (in.pbrReuse)
        m_statistics.reuseSurfaces += preparedSurfaces;
      in.workers.run(count ? 2 : 0, [&](size_t table) {
        for (size_t index = 0; index < count; ++index) {
          const uint64_t temporalId = m_layouts[index].temporalId;
          if (!temporalId)
            continue;
          auto instance = prepared.instances[index];
          if (table == 0) {
            const auto &vertices = m_tailViews[index]->vertices;
            for (const auto &preparedSurface : instance)
              in.pendingVertices.emplace(
                  {temporalId, preparedSurface.draw.instanceIndex, preparedSurface.draw.surfaceIndex},
                  vertices.at(preparedSurface.draw.surfaceIndex));
          } else
            // (With the UV transform it was traced with: textureMotion takes the
            // next frame's against it. Left out, every history had the resting
            // transform, and a surface with a texture offset moved by all of its
            // offset each frame: motion vectors that pointed its history
            // somewhere else on the texture.)
            for (auto &preparedSurface : instance)
              in.history.stage(std::move(preparedSurface.draw), temporalId, preparedSurface.animationFrame,
                               preparedSurface.uv);
        }
      });
      if (in.temporalTicks)
        *in.temporalTicks += ticks() - stageStart;
    }

    scene::StaticScene *m_statics = nullptr;
    std::vector<Unit> m_units;
    std::unordered_map<const void *, std::vector<uint32_t>> m_geometryUnits;
    std::vector<uint32_t> m_readdress, m_temporalPending;
    std::shared_ptr<Prefix> m_current;
    std::vector<std::shared_ptr<Prefix>> m_pool;
    std::vector<Placement> m_placements;
    std::vector<const MaterialSlots *> m_placementSlots;
    uint64_t m_generation = 0, m_prefixVersion = 0;
    bool m_prefixPatched = false; // since m_prefixVersion
    // With fixed places: the units taken out of the prefix since patch() (their
    // indices in its records) and their materials. Unsettled: the static part of
    // a frame has begun and not ended; found so by the next frame (an exception
    // left it halfway), the prefix is torn and laid out again.
    std::vector<uint32_t> m_gone;
    std::vector<std::shared_ptr<scene::Material>> m_releasing;
    bool m_torn = false, m_unsettled = false;
    ChangeLog m_surfaceLog, m_requestLog;
    struct Room {
      std::vector<TraceSurface> surfaces;
      std::vector<PrimaryDraw> primary;
    };
    std::future<Room> m_room;         // makeRoom()
    std::vector<uint8_t> m_slotBytes; // scratch
    std::vector<Place> m_splicePlaces;
    std::vector<InstanceInput> m_spliceInputs;
    std::vector<uint64_t> m_tailStaticHashes;
    uint64_t m_tailStaticContent = 0;
    uint64_t m_unitsReuse = 0; // the units' parts of the reuse signature
    bool m_reuseKnown = false; // every unit's is in it
    bool m_layoutDirty = true, m_rescan = true, m_temporalSteady = false;
    Tail m_tail;
    size_t m_tailInstances = 0;
    std::vector<const View *> m_views, m_tailViews;
    std::vector<const MaterialSlots *> m_surfaceSlots;
    std::vector<uint32_t> m_woundSlots;    // per tail instance: its cut texture's slot
    std::pair<size_t, size_t> m_records{}; // the frame's wound records: first table index, count
    size_t m_woundVertices = 0;
    std::vector<Layout> m_layouts;
    // The tail's materials that are not the prefix's, kept from frame to frame
    // (buildTail), in the order of their first use, and with how many of the
    // tail's requests and materialBytes there are after each.
    struct TailSlots {
      MaterialSlots slots;
      size_t order = 0;
    };
    struct TailMaterial {
      const scene::Material *material = nullptr; // its requests keep it alive
      size_t requests = 0, bytes = 0;
    };
    struct TailKey {
      const Prefix *prefix = nullptr;
      size_t base = 0, limit = 0;
      uint64_t epoch = 0;
      bool operator==(const TailKey &) const = default;
    };
    std::unordered_map<const scene::Material *, TailSlots> m_tailMaterials;
    std::vector<TailMaterial> m_tailOrder;
    std::map<MapKey, uint32_t> m_tailMaps;
    TailKey m_tailKey;
    uint64_t m_slotEpoch = 0; // changes with the prefix's materials and maps
    std::vector<uint8_t> m_woundBytes;
    std::vector<Flags> m_taskFlags;
    std::vector<uint64_t> m_taskReuse;
    std::vector<Unit> m_left; // units gone, whose memory is still to be freed
    Flags m_flags;
    uint64_t m_geometryDigest = seed, m_reuseSignature = seed;
    Statistics m_statistics;
  };
} // namespace remix::trace
