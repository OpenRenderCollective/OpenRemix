#include "scene/material_overrides.h"
#include "scene/blend_type.h"

#include <algorithm>
#include <cmath>

namespace remix::scene {
  namespace {
    float clampFinite(float v, float lo, float hi, float fallback) {
      return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
    }
  } // namespace

  std::shared_ptr<Material> applyMaterialOverride(const std::shared_ptr<Material> &base,
                                                  const MaterialOverride &ov, bool textured) {
    if (!base || !ov.enabled || ov.isIdentity())
      return base;

    auto m = std::make_shared<Material>(*base);
    m->retired = false;

    const bool wasTransmission = m->transmission;

    // --- Transparency & surface mode ---
    if (ov.surfaceMode == MaterialOverride::SurfaceMode::Opaque) {
      m->transmission = false;
      m->transmittanceDistance = 0.f;
      m->thinWallThickness = 0.f;
      m->fogBody = false;
      m->caustics = false;
      m->translucent = false;
      m->forceOpaque = !ov.overrideBlendType && !(ov.overrideOpacity && ov.opacity < 1.f);
    } else if (ov.surfaceMode == MaterialOverride::SurfaceMode::Translucent) {
      m->transmission = true;
      m->translucent = true;
      m->forceOpaque = false;
      m->drawAlpha = false;
      m->compare = 7;
      m->blendOverride = false;
      if (!wasTransmission) {
        m->refractiveIndex = 1.5f;
        m->transmittanceDistance = 1.f;
        m->thinWallThickness = 1.f;
        m->fogBody = false;
        m->roughness = 0.04f;
        m->metallic = 0.f;
        m->roughnessTexture.reset();
        m->metallicTexture.reset();
        m->remap[0] = {};
        m->remap[1] = {};
      }
    }

    // --- Transmissive / glass / water parameters ---
    if (m->transmission) {
      if (ov.overrideRefractiveIndex)
        m->refractiveIndex = clampFinite(ov.refractiveIndex, 1.f, 4.f, 1.5f);
      else if (!(m->refractiveIndex >= 1.f))
        m->refractiveIndex = 1.5f;

      if (ov.overrideTransmittanceColor) {
        for (int c = 0; c < 3; ++c)
          m->tint[c] = clampFinite(ov.transmittanceColor[c], 0.f, 1.f, 1.f);
      } else {
        for (int c = 0; c < 3; ++c)
          m->tint[c] = clampFinite(m->tint[c], 0.f, 1.f, 1.f);
      }

      if (ov.overrideTransmittanceDistance)
        m->transmittanceDistance = clampFinite(ov.transmittanceDistance, 1e-4f, 65504.f, 1.f);
      else if (!(m->transmittanceDistance > 0.f))
        m->transmittanceDistance = 1.f;

      if (ov.overrideThinWall)
        m->thinWallThickness = ov.thinWall ? clampFinite(ov.thinWallThickness, 1e-4f, 65504.f, 1.f) : 0.f;

      if (ov.overrideFogBody && m->thinWallThickness == 0.f) {
        m->fogBody = ov.fogBody;
        if (m->fogBody) {
          const float fogEnd = clampFinite(ov.fogEnd, 1e-2f, 65504.f, 128.f);
          m->transmittanceDistance = fogEnd;
          m->fogStart = clampFinite(ov.fogStart, -65504.f, fogEnd - 1e-3f, 0.f);
          for (int c = 0; c < 3; ++c)
            m->refractTint[c] = clampFinite(ov.refractTint[c], 0.f, 1.f, 1.f);
        }
      } else if (m->thinWallThickness > 0.f) {
        m->fogBody = false;
      }

      m->caustics = ov.overrideCaustics ? (ov.caustics && m->normalTexture) : (m->translucent && m->normalTexture);
    } else {
      // --- Opaque / blended albedo, opacity, alpha test & blend mode ---
      const float scale = clampFinite(ov.albedoScale, 0.f, 16.f, 1.f);
      const float bias = clampFinite(ov.albedoBias, -2.f, 2.f, 0.f);
      bool edited = false;
      for (int c = 0; c < 3; ++c)
        edited |= ov.albedoTint[c] * ov.albedoScale != ov.modAlbedo[c];
      const bool replaces = ov.albedoReplaces && !textured;
      const bool tints = !ov.albedoReplaces || edited;
      for (int c = 0; c < 3; ++c) {
        const float color = clampFinite(ov.albedoTint[c], 0.f, 4.f, 1.f) * scale;
        if (replaces)
          m->tint[c] = color;
        else if (tints)
          m->tint[c] = std::max(0.f, m->tint[c] * color);
        m->albedoBias[c] = clampFinite(m->albedoBias[c] + bias, -2.f, 2.f, 0.f);
      }

      if (ov.overrideOpacity) {
        m->tint[3] = clampFinite(ov.opacity, 0.f, 1.f, 1.f);
        m->translucent = m->tint[3] < 1.f;
        if (m->translucent)
          m->forceOpaque = false;
      }

      if (ov.overrideAlphaTest) {
        m->drawAlpha = false;
        m->compare = std::min(ov.alphaTestCompare, 7u);
        m->reference = clampFinite(ov.alphaTestReference, 0.f, 1.f, 0.5f);
      }

      if (ov.overrideBlendType) {
        m->drawAlpha = false;
        m->forceOpaque = false;
        const auto factors = blendTypeFactors(uint32_t(std::clamp(ov.blendType, 0, 10)), ov.invertedBlend);
        m->blendOverride = true;
        m->blendSrc = factors[0];
        m->blendDst = factors[1];
      }
    }

    // --- Roughness & Metallic scale + bias ---
    const float rScale = clampFinite(ov.roughnessScale, 0.f, 8.f, 1.f);
    const float rBias = clampFinite(ov.roughnessBias, -2.f, 2.f, 0.f);
    const float mScale = clampFinite(ov.metallicScale, 0.f, 8.f, 1.f);
    const float mBias = clampFinite(ov.metallicBias, -2.f, 2.f, 0.f);
    m->roughnessScale = m->roughnessScale * rScale;
    m->roughnessBias = m->roughnessBias * rScale + rBias;
    m->metallicScale = m->metallicScale * mScale;
    m->metallicBias = m->metallicBias * mScale + mBias;

    if (ov.overridePbrBlur)
      m->pbrBlur = clampFinite(ov.pbrBlur, 0.f, 15.f, 0.f);

    if (ov.overrideMetalColor) {
      m->metalColored = true;
      for (int c = 0; c < 3; ++c)
        m->metalColor[c] = clampFinite(ov.metalColor[c], 0.f, 1.f, 1.f);
    }

    // --- Normal strength & orientation ---
    m->normalStrength = clampFinite(m->normalStrength * ov.normalStrength, 0.f, 8.f, 1.f);
    if (ov.flipNormalY) {
      if (m->normalEncoding == 3)
        m->normalEncoding = 2;
      else if (m->normalEncoding == 0 || m->normalEncoding == 2)
        m->normalEncoding = 3;
    }

    if (ov.overrideDirectSpecular)
      m->suppressDirectSpecular = ov.suppressDirectSpecular;

    // --- Emission & Self-Illumination ---
    if (ov.overrideEmission) {
      const float intensity = clampFinite(ov.emissiveIntensity, 0.f, 1e6f, 0.f);
      for (int c = 0; c < 3; ++c)
        m->emission[c] = clampFinite(ov.emissiveColor[c], 0.f, 1e4f, 0.f) * intensity;
      m->suppressEmissionLight = ov.suppressEmissionLight;
      m->emissionCache.clear();
    }

    if (ov.overrideSelfIllumination && !m->transmission) {
      uint8_t mode = std::min<uint8_t>(ov.selfIllumination, 3);
      if (mode == 3 && !m->emissionTexture)
        mode = 1; // Emissive alpha requires an emissive texture; fall back to unlit.
      m->selfIllumination = mode;
      m->selfIlluminationScale = clampFinite(ov.selfIlluminationScale, 1e-3f, 100.f, 1.f);
      m->emissionCache.clear();
    }

    // --- Iridescence / Thin-film ---
    const bool filmSlotOccupied = m->gradient || m->portalRim || m->solidEnergy || m->blendModulation ||
                                  m->colorModulation || (m->fogBody && m->transmission);
    if (ov.overrideIridescence && !m->rayPortal && !filmSlotOccupied) {
      auto &film = m->iridescence;
      film.strength = clampFinite(ov.iridescenceStrength, 0.f, 1.f, 0.f);
      film.ior = clampFinite(ov.iridescenceIor, 1.f, 3.f, 1.5f);
      film.thickness = clampFinite(ov.iridescenceThickness, 0.f, 2000.f, 200.f);
      film.min = clampFinite(ov.iridescenceMin, 0.f, 2000.f, 100.f);
      film.max = clampFinite(ov.iridescenceMax, film.min, 2000.f, std::max(film.min, 800.f));
      film.flowAmplitude = clampFinite(ov.iridescenceFlowAmplitude, 0.f, 2000.f, 0.f);
      film.flowScale = clampFinite(ov.iridescenceFlowScale, 1e-3f, 1000.f, 1.f);
      film.flowSpeed = clampFinite(ov.iridescenceFlowSpeed, -100.f, 100.f, 0.1f);
      film.structural = clampFinite(ov.iridescenceStructural, 0.f, 1.f, 0.f);
      film.fromAlpha = ov.iridescenceFromAlpha;
    }

    // --- OpenPBR's layers (on a translucent material: one that transmits) ---
    if (ov.overrideLayers && (m->transmission || !m->translucent)) {
      const auto &in = ov.layers;
      auto &out = m->openPbr;
      out.enabled = true;
      out.baseWeight = clampFinite(in.baseWeight, 0.0f, 1.0f, 1.0f);
      out.diffuseRoughness = clampFinite(in.diffuseRoughness, 0.0f, 1.0f, 0.0f);
      out.specularWeight = clampFinite(in.specularWeight, 0.0f, 8.0f, 1.0f);
      out.specularIor = clampFinite(in.specularIor, 1.0f, 3.0f, 1.5f);
      out.anisotropy = clampFinite(in.anisotropy, 0.0f, 1.0f, 0.0f);
      out.coatWeight = clampFinite(in.coatWeight, 0.0f, 1.0f, 0.0f);
      out.coatRoughness = clampFinite(in.coatRoughness, 0.0f, 1.0f, 0.0f);
      out.coatIor = clampFinite(in.coatIor, 1.0f, 3.0f, 1.6f);
      out.coatDarkening = clampFinite(in.coatDarkening, 0.0f, 1.0f, 1.0f);
      out.fuzzWeight = clampFinite(in.fuzzWeight, 0.0f, 1.0f, 0.0f);
      out.fuzzRoughness = clampFinite(in.fuzzRoughness, 0.0f, 1.0f, 0.5f);
      out.coatAnisotropy = clampFinite(in.coatAnisotropy, 0.0f, 1.0f, 0.0f);
      out.tangentRotation = clampFinite(in.tangentRotation, 0.0f, 1.0f, 0.0f);
      out.transmissionWeight = clampFinite(in.transmissionWeight, 0.0f, 1.0f, 1.0f);
      out.dispersionScale = clampFinite(in.dispersionScale, 0.0f, 1.0f, 0.0f);
      out.dispersionAbbe = clampFinite(in.dispersionAbbe, 1e-3f, 1e6f, 20.0f);
      out.coatTangentRotation = clampFinite(in.coatTangentRotation, 0.0f, 1.0f, 0.0f);
      out.scatterAnisotropy = clampFinite(in.scatterAnisotropy, -.95f, .95f, 0.0f);
      for (int c = 0; c < 3; ++c) {
        out.scatter[c] = clampFinite(in.scatter[c], 0.f, 1.f, 0.f);
        out.baseColor[c] = clampFinite(in.baseColor[c], 0.f, 1.f, .8f);
      }
      for (int c = 0; c < 3; ++c) {
        out.specularColor[c] = clampFinite(in.specularColor[c], 0.f, 1.f, 1.f);
        out.coatColor[c] = clampFinite(in.coatColor[c], 0.f, 1.f, 1.f);
        out.fuzzColor[c] = clampFinite(in.fuzzColor[c], 0.f, 1.f, 1.f);
      }
    }

    // --- Subsurface scattering ---
    // (On a glass: with OpenPBR's layers, the subsurface of its share that does not transmit.)
    if (ov.overrideSubsurface && (!m->transmission || m->openPbr.enabled)) {
      auto &sss = m->subsurface;
      sss.weight = clampFinite(ov.sssWeight, 0.f, 1.f, 0.f);
      sss.diffusionProfile = ov.sssDiffusionProfile;
      for (int c = 0; c < 3; ++c) {
        sss.radius[c] = clampFinite(ov.sssRadius[c], 0.f, 100.f, 0.5f);
        sss.transmittance[c] = clampFinite(ov.sssTransmittance[c], 0.f, 1.f, 1.f);
        sss.singleScatteringAlbedo[c] = clampFinite(ov.sssSingleScatteringAlbedo[c], 0.f, 1.f, 0.5f);
      }
      sss.radiusScale = clampFinite(ov.sssRadiusScale, 1e-4f, 100000.f, 200.f);
      sss.maxSampleRadius = clampFinite(ov.sssMaxSampleRadius, 1e-3f, 1.f, 1.f);
      sss.anisotropy = clampFinite(ov.sssAnisotropy, -0.9f, 0.9f, 0.f);
      sss.measurementDistance = sss.diffusionProfile
                                    ? 0.f
                                    : clampFinite(ov.sssMeasurementDistance, 1e-3f, 1000.f, 1.f);
      if (sss.weight > 0.f) {
        if (sss.diffusionProfile && sss.radius[0] <= 0.f && sss.radius[1] <= 0.f && sss.radius[2] <= 0.f)
          sss.radius[0] = sss.radius[1] = sss.radius[2] = 0.05f;
        // Thin-opaque Hanrahan scattering computes tau = -log(transmittance) * depth;
        // pure white (1,1,1) produces tau == 0 and zero scattering, so fall back to neutral 0.5.
        if (!sss.diffusionProfile && sss.transmittance[0] >= 0.9999f && sss.transmittance[1] >= 0.9999f &&
            sss.transmittance[2] >= 0.9999f)
          sss.transmittance[0] = sss.transmittance[1] = sss.transmittance[2] = 0.5f;
      }
    }

    // --- Height-map displacement ---
    if (ov.overrideDisplacement && m->heightTexture) {
      m->displaceIn = clampFinite(ov.displaceIn, 0.f, 65504.f, 0.f);
      m->displaceOut = clampFinite(ov.displaceOut, 0.f, 65504.f, 0.f);
    }

    // Enable PBR shading whenever any PBR / glossy / metallic / optical feature is active.
    const bool pbrTouched = ov.forcePbr || rScale != 1.f || rBias != 0.f || mScale != 1.f || mBias != 0.f ||
                            ov.overrideMetalColor || ov.overridePbrBlur || m->iridescence.strength > 0.f ||
                            m->subsurface.weight > 0.f || m->transmission || m->openPbr.enabled;
    if (pbrTouched)
      m->pbr = true;

    return m;
  }
} // namespace remix::scene
