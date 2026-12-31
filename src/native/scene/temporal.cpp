#include "scene/temporal.h"

namespace remix::scene {
  void TemporalHistory::begin(TemporalEpoch epoch, uint64_t integrator, uint32_t width, uint32_t height) {
    m_pending.clear();
    m_nextEpoch = epoch;
    m_nextIntegrator = integrator;
    m_nextWidth = width;
    m_nextHeight = height;
    m_reset = !m_frames || epoch != m_epoch || integrator != m_integrator || width != m_width || height != m_height;
  }
  uint64_t TemporalHistory::materialSignature(const Draw &draw) {
    const auto &m = *draw.material;
    uint64_t hash = m.texture->fingerprint();
    auto add = [&](const auto &v) { hash = hashBytes(&v, sizeof(v), hash); };
    add(m.tint);
    add(m.emission);
    add(m.suppressEmissionLight);
    add(m.selfIllumination);
    add(m.selfIlluminationScale);
    add(m.roughness);
    add(m.metallic);
    add(m.pbr);
    add(m.normalEncoding);
    add(m.albedoBias);
    add(m.roughnessScale);
    add(m.roughnessBias);
    add(m.metallicScale);
    add(m.metallicBias);
    add(m.normalStrength);
    add(m.forceOpaque);
    add(m.pbrBlur);
    add(m.metalColored);
    add(m.metalColor);
    add(m.thinWallThickness);
    add(m.caustics);
    add(m.iridescence.strength);
    add(m.iridescence.ior);
    add(m.iridescence.thickness);
    add(m.iridescence.min);
    add(m.iridescence.max);
    add(m.iridescence.flowAmplitude);
    add(m.iridescence.flowScale);
    add(m.iridescence.flowSpeed);
    add(m.iridescence.structural);
    add(m.iridescence.fromAlpha);
    if (m.openPbr.enabled) {
      const auto &l = m.openPbr;
      add(l.baseWeight);
      add(l.diffuseRoughness);
      add(l.specularWeight);
      add(l.specularColor);
      add(l.specularIor);
      add(l.anisotropy);
      add(l.coatWeight);
      add(l.coatColor);
      add(l.coatRoughness);
      add(l.coatIor);
      add(l.coatDarkening);
      add(l.fuzzWeight);
      add(l.fuzzColor);
      add(l.fuzzRoughness);
      if (l.weightTexture)
        add(l.weightTexture->fingerprint());
      if (l.tintTexture)
        add(l.tintTexture->fingerprint());
      add(l.coatAnisotropy);
      add(l.tangentRotation);
      add(l.transmissionWeight);
      add(l.scatter);
      add(l.baseColor);
      add(l.dispersionScale);
      add(l.dispersionAbbe);
      add(l.coatTangentRotation);
      add(l.scatterAnisotropy);
      for (const auto *map : {&l.specularTexture, &l.coatTexture, &l.roughnessTexture, &l.coatNormalTexture,
                              &l.tangentTexture, &l.coatTangentTexture, &l.indexTexture, &l.transmissionTexture,
                              &l.scatterTexture})
        if (*map)
          add((*map)->fingerprint());
    }
    add(m.subsurface.weight);
    add(m.subsurface.diffusionProfile);
    add(m.subsurface.radius);
    add(m.subsurface.radiusScale);
    add(m.subsurface.maxSampleRadius);
    add(m.subsurface.anisotropy);
    add(m.subsurface.transmittance);
    add(m.subsurface.measurementDistance);
    add(m.subsurface.singleScatteringAlbedo);
    for (const auto &r : m.remap) {
      add(r.channel);
      add(r.curve);
      add(r.invert);
      add(r.exponent);
      add(r.bias);
      add(r.scale);
    }
    add(m.scrollLayers);
    add(m.scroll);
    if (m.normalFlow) {
      const auto &f = *m.normalFlow;
      add(f.transform);
      add(f.noiseScale);
      add(f.rate);
      add(f.distance);
      add(f.strength);
      add(f.flow->fingerprint());
      add(f.noise->fingerprint());
    }
    add(m.refractiveIndex);
    add(m.transmittanceDistance);
    add(m.fogBody);
    add(m.refractTint);
    add(m.fogStart);
    if (m.roughnessTexture)
      add(m.roughnessTexture->fingerprint());
    if (m.metallicTexture)
      add(m.metallicTexture->fingerprint());
    if (m.normalTexture)
      add(m.normalTexture->fingerprint());
    if (m.reliefField)
      add(m.reliefField->fingerprint());
    add(m.reliefCones);
    add(m.displaceIn);
    add(m.displaceOut);
    if (m.emissionTexture)
      add(m.emissionTexture->fingerprint());
    add(m.compare);
    add(m.reference);
    add(m.drawAlpha);
    add(m.blendOverride);
    add(m.blendSrc);
    add(m.blendDst);
    add(m.translucent);
    add(m.transmission);
    add(m.filter);
    add(m.wrapU);
    add(m.wrapV);
    add(m.rows);
    add(m.columns);
    add(m.fps);
    const auto &b = draw.blend;
    add(b.enabled);
    add(b.mask);
    add(b.colorOp);
    add(b.color1);
    add(b.color2);
    add(b.alphaOpTexture);
    add(b.alpha1);
    add(b.alpha2);
    add(b.factor);
    add(draw.ignoreAlpha);
    add(draw.decal);
    add(draw.terrain);
    add(draw.alphaOverride);
    add(draw.compare);
    add(draw.reference);
    add(draw.doubleSided);
    return hash;
  }
  const TemporalHistory::SurfaceHistory *TemporalHistory::previous(const Draw &draw) const {
    // Materials and textures are immutable once shared, so the stored draw's
    // signature equals the one it had when it was staged.
    const auto *p = previousGeometry(draw);
    return p && materialSignature(p->draw) == materialSignature(draw) ? p : nullptr;
  }
  const TemporalHistory::SurfaceHistory *TemporalHistory::previousGeometry(const Draw &draw,
                                                                           uint64_t instanceId) const {
    if (m_reset || !instanceId)
      return nullptr;
    const TemporalKey key{instanceId, draw.instanceIndex, draw.surfaceIndex};
    const auto *found = m_previous.find(key);
    if (!found && m_fallback)
      found = m_fallback->previous(key);
    if (!found)
      return nullptr;
    const auto &p = *found;
    // Retained meshes preserve vertex identity, including changed bones. Streamed
    // replacements need both an explicit correspondence guarantee and exact
    // topology lineage; an update/storage hint alone is insufficient.
    const bool retained = p.draw.mesh == draw.mesh && p.draw.surface == draw.surface;
    const bool corresponding = draw.mesh && p.draw.mesh && draw.mesh->motionCorrespondence &&
                               p.draw.mesh->motionCorrespondence && draw.mesh->updateStream &&
                               draw.mesh->updateStream == p.draw.mesh->updateStream;
    if ((!retained && !corresponding) || p.draw.classification != draw.classification)
      return nullptr;
    return &p;
  }
  const TemporalHistory::SurfaceHistory *TemporalHistory::previousPlacement(const Draw &draw,
                                                                            uint64_t instanceId) const {
    if (m_reset || !instanceId || draw.classification != 1)
      return nullptr;
    const auto *found = m_previous.find({instanceId, draw.instanceIndex, draw.surfaceIndex});
    // A mesh with more surfaces than the last one: they all share its place.
    if (!found && draw.surfaceIndex)
      found = m_previous.find({instanceId, draw.instanceIndex, 0});
    return found && found->draw.classification == 1 ? found : nullptr;
  }
  void TemporalHistory::stage(Draw &&draw, uint32_t textureFrame) {
    const uint64_t instanceId = draw.instanceId;
    stage(std::move(draw), instanceId, textureFrame);
  }
  void TemporalHistory::stage(Draw &&draw, uint64_t instanceId, uint32_t textureFrame, const std::array<float, 4> &uv) {
    if (!instanceId)
      return;
    const TemporalKey key{instanceId, draw.instanceIndex, draw.surfaceIndex};
    draw.instanceId = instanceId;
    m_pending.emplace(key, std::move(draw), textureFrame, uv);
  }
  void TemporalHistory::commit() {
    // Keep both tables' storage: the old history is released here and the
    // emptied table is refilled by the next frame's stage() calls.
    std::swap(m_previous, m_pending);
    m_pending.clear();
    m_epoch = m_nextEpoch;
    m_integrator = m_nextIntegrator;
    m_width = m_nextWidth;
    m_height = m_nextHeight;
    ++m_frames;
  }
  void TemporalHistory::clear() {
    m_previous.clear();
    m_pending.clear();
    m_frames = 0;
    m_reset = true;
  }
} // namespace remix::scene
