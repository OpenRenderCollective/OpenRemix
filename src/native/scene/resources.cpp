#include "scene/resources.h"
#include "scene/emission.h"
#include "scene/images.h"
#include "scene/validation.h"
#include <remix/remix_native_ext.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numeric>
#include <tuple>

namespace remix {
  using namespace scene;
  using namespace scene::detail;

  NativeResources::NativeResources() { reset(); }

  void NativeResources::reset() {
    m_bakeScene.reset();
    m_reflectionVolumes.reset();
    m_materialReflections.reset();
    m_bakeInstances.clear();
    m_bakeLights.clear();
    m_publishedBakeLightValidity.reset();
    m_draws.clear();
    m_frameIds.clear();
    m_hiddenTextures.clear();
    m_uiDraws.clear();
    m_overlay.clear();
    m_halos.clear();
    m_haloDraws = 0;
    m_selectedTextureHalo = 0;
    m_volumeShafts.clear();
    m_flowRender = {};
    m_masks.clear();
    m_maskDraws = 0;
    m_cutGroups = 0;
    m_cameraCull = 0;
    // Handles keep counting up: one issued before a restart never names a new instance.
    m_retained.clear();
    m_retainedIndex.clear();
    m_retainedWatch = 0;
    m_retainedStats = {};
    m_staticDrawn = false;
    m_staticDraws = m_staticEmissive = 0;
    m_staticPlacement.clear();
    m_staticChanges.clear();
    ++m_staticEpoch;
    m_materials.clear();
    m_modMaterials.clear();
    m_modParts.clear();
    m_modMerged.clear();
    m_materialOverrides.clear();
    m_overrideRevisions.clear();
    m_overrideMerged.clear();
    m_instanceColored.clear();
    m_meshes.clear();
    m_surfaceContent.clear();
    m_textures.clear();
    m_uiTextures.clear();
    m_paths.clear();
    m_white.reset();
    m_default.reset();
    m_cameraValid = {};
    m_temporalEpoch = {};
    m_skyRadiance = {};
    m_cameraMedium = {};
    m_cameraMediumFog = false;
    m_screenCameras = {};
    m_lights.clear();
    m_iesProfiles.reset();
    m_iesIndex.clear();
    m_cookieTextures.clear();
    m_light = {};
    m_dome = {};
    m_frameLights.clear();
    m_publishedLights.clear();
    m_lightsPublished = false;
    m_replica = false;
    m_replicaChanges.clear();
    for (auto &view : m_views)
      view = identity();
    for (auto &projection : m_projections)
      projection = identity();
    for (auto &camera : m_cameras) {
      camera = identity();
    }
    for (auto &depth : m_reverseDepth)
      depth = {0, 0, -1, 1};
    m_authoredViews = m_views;
    m_authoredProjections = m_projections;
    m_stereo = {};
    m_authoredCameras = m_cameras;
    m_authoredReverseDepth = m_reverseDepth;
    m_freeCamActive = false;
    std::fill(std::begin(m_tint), std::end(m_tint), 0.0f);
  }

  void NativeResources::finishFrame() {
    // Materials made from others hold their whole textures: they go some time
    // after the last of what they were made from.
    if (++m_framesFinished % 128 == 0) {
      std::erase_if(m_modMerged, [](const auto &e) { return e.second.mod.expired() || e.second.original.expired(); });
      std::erase_if(m_overrideMerged, [](const auto &e) { return e.second.base.expired(); });
      std::erase_if(m_instanceColored, [](const auto &e) { return e.second.base.expired(); });
    }
    m_draws.clear();
    m_staticDrawn = false;
    m_staticDraws = m_staticEmissive = 0;
    m_staticPlacement.clear();
    m_frameIds.clear();
    m_uiDraws.clear();
    m_halos.clear();
    m_haloDraws = 0;
    m_volumeShafts.clear();
    m_masks.clear();
    m_maskDraws = 0;
    m_cutGroups = 0;
    m_cameraCull = 0;
    m_light = {};
    m_dome = {};
    m_frameLights.clear();
    m_publishedLights.clear();
    m_lightsPublished = false;
  }

  void NativeResources::setTextureHidden(uint64_t hash, bool hidden) {
    if (!hash)
      return;
    if (hidden)
      m_hiddenTextures.insert(hash);
    else
      m_hiddenTextures.erase(hash);
    restartStatic();
  }

  void NativeResources::clearHiddenTextures() {
    if (!m_hiddenTextures.empty()) {
      m_hiddenTextures.clear();
      restartStatic();
    }
  }

  void NativeResources::syncHiddenTextures(const std::vector<uint64_t> &hashes) {
    std::unordered_set<uint64_t> next(hashes.begin(), hashes.end());
    if (next != m_hiddenTextures) {
      m_hiddenTextures = std::move(next);
      restartStatic();
    }
  }

  void NativeResources::syncMaterialOverrides(const scene::MaterialOverrideMap &overrides) {
    bool changed = false;
    for (const auto &[hash, oldOv] : m_materialOverrides) {
      auto it = overrides.find(hash);
      if (it == overrides.end() || it->second != oldOv) {
        m_overrideRevisions[hash] = ++m_nextOverrideRevision;
        changed = true;
      }
    }
    for (const auto &[hash, newOv] : overrides) {
      if (m_materialOverrides.find(hash) == m_materialOverrides.end()) {
        m_overrideRevisions[hash] = ++m_nextOverrideRevision;
        changed = true;
      }
    }
    if (!changed)
      return;
    m_materialOverrides = overrides;
    for (auto it = m_overrideMerged.begin(); it != m_overrideMerged.end();) {
      if (it->second.base.expired()) {
        it = m_overrideMerged.erase(it);
        continue;
      }
      const auto revIt = m_overrideRevisions.find(it->second.hash);
      const uint64_t rev = revIt == m_overrideRevisions.end() ? 0 : revIt->second;
      if (it->second.revision != rev)
        it = m_overrideMerged.erase(it);
      else
        ++it;
    }
    ++m_modGeneration;
    restartStatic();
  }

  std::shared_ptr<scene::Material> NativeResources::applyUserMaterialOverride(
      const std::shared_ptr<scene::Material> &base) {
    if (!base || m_materialOverrides.empty())
      return base;
    uint64_t matchedHash = 0;
    const scene::MaterialOverride *found = nullptr;
    auto tryKey = [&](uint64_t h) {
      if (!h || found)
        return;
      auto it = m_materialOverrides.find(h);
      if (it != m_materialOverrides.end() && it->second.enabled && !it->second.isIdentity()) {
        matchedHash = h;
        found = &it->second;
      }
    };
    if (base->texture)
      tryKey(base->texture->getHash());
    tryKey(base->sourceHash);
    for (uint64_t alt : base->replacementKeys)
      tryKey(alt);
    if (!found)
      return base;

    const auto revIt = m_overrideRevisions.find(matchedHash);
    const uint64_t rev = revIt == m_overrideRevisions.end() ? 0 : revIt->second;
    const uintptr_t cacheKey = reinterpret_cast<uintptr_t>(base.get());
    auto &entry = m_overrideMerged[cacheKey];
    if (entry.merged && entry.base.lock() == base && entry.hash == matchedHash && entry.revision == rev)
      return entry.merged;

    entry.base = base;
    entry.hash = matchedHash;
    entry.revision = rev;
    auto merged = scene::applyMaterialOverride(base, *found);
    // The layers' maps, read before the last merged material lets go of them.
    // One that cannot be read leaves the material's own map.
    if (merged != base && found->overrideLayers && merged->openPbr.enabled) {
      const auto path = [](const std::string &text) {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
      };
      // (Weights, roughnesses and directions are data; colours as their texture is encoded.)
      auto &open = merged->openPbr;
      const std::tuple<const std::string *, std::shared_ptr<scene::Texture> *, bool> maps[] = {
          {&found->layerWeightMap, &open.weightTexture, true},
          {&found->layerTintMap, &open.tintTexture, false},
          {&found->layerSpecularMap, &open.specularTexture, false},
          {&found->layerCoatMap, &open.coatTexture, false},
          {&found->layerRoughnessMap, &open.roughnessTexture, true},
          {&found->layerCoatNormalMap, &open.coatNormalTexture, true},
          {&found->layerTangentMap, &open.tangentTexture, true},
          {&found->layerCoatTangentMap, &open.coatTangentTexture, true},
          {&found->layerIndexMap, &open.indexTexture, true},
          {&found->layerTransmissionMap, &open.transmissionTexture, true},
          {&found->layerScatterMap, &open.scatterTexture, true}};
      for (const auto &[text, texture, data] : maps) {
        if (text->empty())
          continue;
        try {
          const auto file = path(*text);
          *texture = data ? dataTexturePath(file.c_str()) : texturePath(file.c_str());
        } catch (...) {
        }
      }
    }
    entry.merged = std::move(merged);
    return entry.merged;
  }

  std::shared_ptr<scene::Material> NativeResources::instanceColored(const std::shared_ptr<scene::Material> &base,
                                                                    const std::array<float, 3> &emissive,
                                                                    const std::array<float, 3> &transmittance) {
    if (!base)
      return base;
    const float brightness = std::max({base->emission[0], base->emission[1], base->emission[2]});
    const float emissivePeak = brightness > 0 ? std::max({emissive[0], emissive[1], emissive[2]}) : 0;
    const float value = std::max({base->tint[0], base->tint[1], base->tint[2]});
    const float glassPeak =
        base->transmission && value > 0 ? std::max({transmittance[0], transmittance[1], transmittance[2]}) : 0;
    if (!(emissivePeak > 0) && !(glassPeak > 0))
      return base;
    // The colours' ratios in 64 steps: one changing over time makes a bounded
    // number of materials.
    uint64_t steps = 0;
    float e[3] = {}, g[3] = {};
    for (unsigned c = 0; c < 3; ++c) {
      const auto eStep = emissivePeak > 0 ? uint64_t(std::lround(emissive[c] / emissivePeak * 63)) : 0;
      const auto gStep = glassPeak > 0 ? uint64_t(std::lround(transmittance[c] / glassPeak * 63)) : 0;
      e[c] = float(eStep) / 63;
      g[c] = float(gStep) / 63;
      steps |= (eStep | gStep << 18) << (6 * c);
    }
    steps |= uint64_t(emissivePeak > 0) << 36 | uint64_t(glassPeak > 0) << 37;
    const uint64_t cacheKey = (uint64_t(reinterpret_cast<uintptr_t>(base.get())) * 0x9e3779b97f4a7c15ull) ^ steps;
    if (auto found = m_instanceColored.find(cacheKey);
        found != m_instanceColored.end() && found->second.base.lock() == base)
      return found->second.colored;
    if (m_instanceColored.size() >= 1024) {
      std::erase_if(m_instanceColored, [](const auto &entry) { return entry.second.base.expired(); });
      if (m_instanceColored.size() >= 1024)
        m_instanceColored.clear();
    }
    // What a texture multiplies a colour by, as a hue: taken out of the
    // colour, so that a texture painted in the authored colour shows the one
    // asked for.
    auto hueOf = [](const std::shared_ptr<scene::Texture> &texture) {
      std::array<float, 3> hue{1, 1, 1};
      if (texture) {
        const auto mean = scene::textureMeanColor(*texture);
        if (const float most = std::max({mean[0], mean[1], mean[2]}); most > 0)
          for (unsigned c = 0; c < 3; ++c)
            hue[c] = std::max(mean[c] / most, .125f);
      }
      return hue;
    };
    auto colored = std::make_shared<scene::Material>(*base);
    if (emissivePeak > 0) {
      const auto hue = hueOf(base->selfIllumination ? nullptr : base->emissionTexture);
      for (unsigned c = 0; c < 3; ++c)
        colored->emission[c] = brightness * e[c] / hue[c];
      colored->emissionCache.clear();
    }
    if (glassPeak > 0) {
      // The authored colour's saturation, with the texture's part in it.
      const auto hue = hueOf(base->texture);
      float authored[3];
      for (unsigned c = 0; c < 3; ++c)
        authored[c] = base->tint[c] * hue[c];
      const float most = std::max({authored[0], authored[1], authored[2]});
      const float saturation = most > 0 ? 1 - std::min({authored[0], authored[1], authored[2]}) / most : 0;
      for (unsigned c = 0; c < 3; ++c)
        colored->tint[c] = value * (1 - saturation * (1 - g[c])) / hue[c];
    }
    m_instanceColored[cacheKey] = {base, colored};
    return colored;
  }

  std::shared_ptr<const scene::Material> NativeResources::findMaterialForTexture(uint64_t textureHash,
                                                                                 size_t *matchCount) const {
    if (matchCount)
      *matchCount = 0;
    if (!textureHash)
      return nullptr;
    std::shared_ptr<const scene::Material> best;
    int bestScore = -1;
    size_t count = 0;
    for (const auto &[matHash, mat] : m_materials) {
      if (!mat)
        continue;
      const bool directTex = mat->texture && mat->texture->getHash() == textureHash;
      const bool sourceMatch = mat->sourceHash == textureHash;
      if (!directTex && !sourceMatch)
        continue;
      ++count;
      int score = (directTex ? 16 : 0) + (mat->pbr ? 4 : 0) + (mat->normalTexture ? 4 : 0) +
                  (mat->roughnessTexture ? 2 : 0) + (mat->metallicTexture ? 2 : 0) + (mat->transmission ? 2 : 0);
      if (score > bestScore) {
        bestScore = score;
        best = mat;
      }
    }
    if (matchCount)
      *matchCount = count;
    return best;
  }

  std::vector<scene::PickedSurface> NativeResources::pickSurfacesAt(float ndcX, float ndcY) const {
    if (!m_cameraValid[REMIXAPI_CAMERA_TYPE_WORLD] || !std::isfinite(ndcX) || !std::isfinite(ndcY))
      return {};

    auto buildRay = [&](uint32_t cam, float outOrigin[3], float outDir[3]) -> bool {
      if (cam >= std::size(m_cameraValid) || !m_cameraValid[cam])
        return false;
      float eyePos[3] = {};
      scene::Matrix invRel{};
      try {
        const auto eye = scene::inverse(m_views[cam]);
        std::copy_n(eye.data() + 12, 3, eyePos);
        auto rot = eye;
        rot[12] = rot[13] = rot[14] = 0.f;
        invRel = scene::multiply(rot, scene::inverse(m_projections[cam]));
      } catch (...) {
        try {
          invRel = scene::inverse(m_cameras[cam]);
          eyePos[0] = eyePos[1] = eyePos[2] = 0.f;
        } catch (...) {
          return false;
        }
      }
      auto unproject = [&](float z) {
        const float x = invRel[0] * ndcX + invRel[4] * ndcY + invRel[8] * z + invRel[12];
        const float y = invRel[1] * ndcX + invRel[5] * ndcY + invRel[9] * z + invRel[13];
        const float pz = invRel[2] * ndcX + invRel[6] * ndcY + invRel[10] * z + invRel[14];
        const float w = invRel[3] * ndcX + invRel[7] * ndcY + invRel[11] * z + invRel[15];
        const float invW = std::fabs(w) > 1e-12f ? 1.f / w : 1.f;
        return std::array<float, 3>{eyePos[0] + x * invW, eyePos[1] + y * invW, eyePos[2] + pz * invW};
      };
      const auto nearPt = unproject(0.f);
      const auto farPt = unproject(0.99999f);
      float d[3] = {farPt[0] - nearPt[0], farPt[1] - nearPt[1], farPt[2] - nearPt[2]};
      const float dirLen = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      if (!(dirLen > 1e-8f) || !std::isfinite(dirLen))
        return false;
      outDir[0] = d[0] / dirLen;
      outDir[1] = d[1] / dirLen;
      outDir[2] = d[2] / dirLen;
      outOrigin[0] = nearPt[0];
      outOrigin[1] = nearPt[1];
      outOrigin[2] = nearPt[2];
      return true;
    };

    float worldOrigin[3] = {}, worldDir[3] = {};
    if (!buildRay(REMIXAPI_CAMERA_TYPE_WORLD, worldOrigin, worldDir))
      return {};
    float vmOrigin[3] = {}, vmDir[3] = {};
    const bool haveVmRay = buildRay(REMIXAPI_CAMERA_TYPE_VIEW_MODEL, vmOrigin, vmDir);

    std::unordered_map<uint64_t, scene::PickedSurface> bestByHash;

    auto ensureBounds = [](const scene::Surface &surf) {
      if (surf.boundsValid)
        return;
      if (surf.vertices.empty()) {
        surf.boundsMin = {0.f, 0.f, 0.f};
        surf.boundsMax = {0.f, 0.f, 0.f};
        surf.boundsValid = true;
        return;
      }
      std::array<float, 3> lo = {1e30f, 1e30f, 1e30f};
      std::array<float, 3> hi = {-1e30f, -1e30f, -1e30f};
      for (const auto &v : surf.vertices) {
        for (int a = 0; a < 3; ++a) {
          lo[a] = std::min(lo[a], v.position[a]);
          hi[a] = std::max(hi[a], v.position[a]);
        }
      }
      for (int a = 0; a < 3; ++a) {
        lo[a] -= 1e-2f;
        hi[a] += 1e-2f;
      }
      surf.boundsMin = lo;
      surf.boundsMax = hi;
      surf.boundsValid = true;
    };

    auto rayHitsBox = [](const float o[3], const float d[3], const std::array<float, 3> &lo,
                         const std::array<float, 3> &hi, float tLimit) {
      float tmin = 1e-3f;
      float tmax = tLimit;
      for (int a = 0; a < 3; ++a) {
        if (std::fabs(d[a]) < 1e-12f) {
          if (o[a] < lo[a] || o[a] > hi[a])
            return false;
        } else {
          const float inv = 1.f / d[a];
          float t0 = (lo[a] - o[a]) * inv;
          float t1 = (hi[a] - o[a]) * inv;
          if (t0 > t1)
            std::swap(t0, t1);
          tmin = std::max(tmin, t0);
          tmax = std::min(tmax, t1);
          if (tmax < tmin)
            return false;
        }
      }
      return tmax >= 1e-3f;
    };

    auto testDraw = [&](const scene::Draw &draw) {
      const bool isViewModelCam = draw.camera == REMIXAPI_CAMERA_TYPE_VIEW_MODEL;
      if (draw.ui || draw.reflectionOnly ||
          (draw.camera != REMIXAPI_CAMERA_TYPE_WORLD && !isViewModelCam) ||
          (isViewModelCam && !haveVmRay) ||
          draw.blend.mask == 0 || draw.backdrop == 3 || !draw.surface || !draw.material || isDrawHidden(draw))
        return;
      const float *rayOrigin = isViewModelCam ? vmOrigin : worldOrigin;
      const float *rayDir = isViewModelCam ? vmDir : worldDir;
      uint64_t texHash = 0;
      if (draw.material->texture && !isDefaultTexture(draw.material->texture.get()))
        texHash = draw.material->texture->getHash();
      if (!texHash)
        texHash = draw.material->sourceHash;
      if (!texHash && draw.material->normalTexture && !isDefaultTexture(draw.material->normalTexture.get()))
        texHash = draw.material->normalTexture->getHash();
      if (!texHash)
        texHash = draw.reflectionMaterial;
      if (!texHash)
        return;

      const auto &surf = *draw.surface;
      const bool indexed = !surf.indices.empty();
      const size_t triIndexCount = indexed ? surf.indices.size() : surf.vertices.size();
      if (triIndexCount < 3 || surf.vertices.empty())
        return;

      auto existing = bestByHash.find(texHash);
      float bestT = existing != bestByHash.end() ? existing->second.distance : 1e30f;

      const auto &m = draw.model;
      const bool isIdent = m[0] == 1.f && m[1] == 0.f && m[2] == 0.f && m[3] == 0.f && m[4] == 0.f && m[5] == 1.f &&
                           m[6] == 0.f && m[7] == 0.f && m[8] == 0.f && m[9] == 0.f && m[10] == 1.f && m[11] == 0.f &&
                           m[12] == 0.f && m[13] == 0.f && m[14] == 0.f && m[15] == 1.f;
      float objO[3];
      float objD[3];
      if (isIdent) {
        std::copy_n(rayOrigin, 3, objO);
        std::copy_n(rayDir, 3, objD);
      } else {
        scene::Matrix invModel;
        try {
          invModel = scene::inverse(m);
        } catch (...) {
          return;
        }
        for (int r = 0; r < 3; ++r) {
          objO[r] = invModel[r] * rayOrigin[0] + invModel[4 + r] * rayOrigin[1] + invModel[8 + r] * rayOrigin[2] +
                    invModel[12 + r];
          objD[r] = invModel[r] * rayDir[0] + invModel[4 + r] * rayDir[1] + invModel[8 + r] * rayDir[2];
        }
      }

      const size_t vertCount = surf.vertices.size();
      const bool skinned = surf.bonesPerVertex > 0 && draw.bones && !draw.bones->empty() &&
                           surf.weights.size() >= vertCount * surf.bonesPerVertex &&
                           surf.bones.size() >= vertCount * surf.bonesPerVertex;
      thread_local std::vector<std::array<float, 3>> skinnedPos;
      std::array<float, 3> boundsMin, boundsMax;
      if (skinned) {
        skinnedPos.resize(vertCount);
        boundsMin = {1e30f, 1e30f, 1e30f};
        boundsMax = {-1e30f, -1e30f, -1e30f};
        const auto &bones = *draw.bones;
        const size_t boneCount = bones.size();
        for (size_t vi = 0; vi < vertCount; ++vi) {
          const float *src = surf.vertices[vi].position;
          float dst[3] = {0.f, 0.f, 0.f};
          float totalW = 0.f;
          const size_t base = vi * surf.bonesPerVertex;
          for (uint32_t b = 0; b < surf.bonesPerVertex; ++b) {
            const float w = surf.weights[base + b];
            const uint32_t bi = surf.bones[base + b];
            if (w <= 0.f || bi >= boneCount)
              continue;
            const auto &bm = bones[bi];
            for (int c = 0; c < 3; ++c)
              dst[c] += w * (bm[c] * src[0] + bm[4 + c] * src[1] + bm[8 + c] * src[2] + bm[12 + c]);
            totalW += w;
          }
          if (totalW <= 1e-6f) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
          }
          skinnedPos[vi] = {dst[0], dst[1], dst[2]};
          for (int a = 0; a < 3; ++a) {
            boundsMin[a] = std::min(boundsMin[a], dst[a]);
            boundsMax[a] = std::max(boundsMax[a], dst[a]);
          }
        }
        for (int a = 0; a < 3; ++a) {
          boundsMin[a] -= 1e-2f;
          boundsMax[a] += 1e-2f;
        }
      } else {
        ensureBounds(surf);
        boundsMin = surf.boundsMin;
        boundsMax = surf.boundsMax;
      }

      if (!rayHitsBox(objO, objD, boundsMin, boundsMax, bestT))
        return;

      auto posAt = [&](uint32_t idx) -> const float * {
        return skinned ? skinnedPos[idx].data() : surf.vertices[idx].position;
      };

      bool hitAny = false;
      float hitLocalN[3] = {0.f, 0.f, 1.f};
      for (size_t i = 0; i + 2 < triIndexCount; i += 3) {
        const uint32_t i0 = indexed ? surf.indices[i] : uint32_t(i);
        const uint32_t i1 = indexed ? surf.indices[i + 1] : uint32_t(i + 1);
        const uint32_t i2 = indexed ? surf.indices[i + 2] : uint32_t(i + 2);
        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount)
          continue;
        const float *p0 = posAt(i0);
        const float *p1 = posAt(i1);
        const float *p2 = posAt(i2);
        const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        const float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        const float h[3] = {objD[1] * e2[2] - objD[2] * e2[1], objD[2] * e2[0] - objD[0] * e2[2],
                            objD[0] * e2[1] - objD[1] * e2[0]};
        const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
        if (std::fabs(det) < 1e-12f)
          continue;
        const float invDet = 1.f / det;
        const float s[3] = {objO[0] - p0[0], objO[1] - p0[1], objO[2] - p0[2]};
        const float u = (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]) * invDet;
        if (u < 0.f || u > 1.f)
          continue;
        const float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
        const float v = (objD[0] * q[0] + objD[1] * q[1] + objD[2] * q[2]) * invDet;
        if (v < 0.f || u + v > 1.f)
          continue;
        const float t = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * invDet;
        if (t > 1e-3f && t < bestT) {
          bestT = t;
          hitAny = true;
          hitLocalN[0] = e1[1] * e2[2] - e1[2] * e2[1];
          hitLocalN[1] = e1[2] * e2[0] - e1[0] * e2[2];
          hitLocalN[2] = e1[0] * e2[1] - e1[1] * e2[0];
        }
      }

      if (hitAny) {
        scene::PickedSurface pick;
        pick.textureHash = texHash;
        pick.materialHash = draw.reflectionMaterial;
        pick.distance = bestT;
        for (int a = 0; a < 3; ++a)
          pick.position[a] = rayOrigin[a] + rayDir[a] * bestT;
        float wn[3];
        if (isIdent) {
          std::copy_n(hitLocalN, 3, wn);
        } else {
          for (int r = 0; r < 3; ++r)
            wn[r] = m[r] * hitLocalN[0] + m[4 + r] * hitLocalN[1] + m[8 + r] * hitLocalN[2];
        }
        const float nLen = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
        if (nLen > 1e-8f) {
          const float dot = wn[0] * rayDir[0] + wn[1] * rayDir[1] + wn[2] * rayDir[2];
          const float sign = dot > 0.f ? -1.f / nLen : 1.f / nLen;
          pick.normal[0] = wn[0] * sign;
          pick.normal[1] = wn[1] * sign;
          pick.normal[2] = wn[2] * sign;
        }
        pick.translucent = draw.material->translucent || draw.material->transmission || draw.blend.enabled;
        pick.decal = draw.decal;
        bestByHash[texHash] = pick;
      }
    };

    for (const auto &draw : m_draws)
      testDraw(draw);
    for (const auto &entry : m_retained) {
      if (!entry.visible || !entry.placed || entry.description.hidden || entry.description.halo ||
          entry.description.maskSource)
        continue;
      for (const auto &draw : entry.records)
        testDraw(draw);
    }

    std::vector<scene::PickedSurface> hits;
    hits.reserve(bestByHash.size());
    for (const auto &[hash, pick] : bestByHash)
      hits.push_back(pick);
    std::sort(hits.begin(), hits.end(),
              [](const scene::PickedSurface &a, const scene::PickedSurface &b) { return a.distance < b.distance; });
    if (hits.size() > 12)
      hits.resize(12);
    return hits;
  }

  void NativeResources::appendSelectedTextureHalo() {
    if (!m_selectedTextureHalo)
      return;
    scene::Halo halo{};
    // Exact match to the Textures tab viewport picker cursor (0xE040E8FF = RGB 255, 232, 64).
    halo.color[0] = 1.0f;
    halo.color[1] = 232.f / 255.f;
    halo.color[2] = 64.f / 255.f;
    halo.blurX = 3.5f;
    halo.blurY = 3.5f;
    halo.passes = 2;
    halo.additive = true;
    halo.ignoreZ = false;

    std::vector<scene::Draw> matching;
    auto collect = [&](const scene::Draw &draw) {
      if (m_haloDraws + matching.size() >= maxHaloDraws)
        return;
      if (!draw.surface || !draw.material || draw.ui || draw.viewModel || !draw.rasterVisible || isDrawHidden(draw))
        return;
      const uint64_t texHash =
          draw.material->texture && !isDefaultTexture(draw.material->texture.get()) ? draw.material->texture->getHash() : 0;
      const uint64_t normHash = draw.material->normalTexture && !isDefaultTexture(draw.material->normalTexture.get())
                                    ? draw.material->normalTexture->getHash()
                                    : 0;
      if (texHash != m_selectedTextureHalo && draw.material->sourceHash != m_selectedTextureHalo &&
          normHash != m_selectedTextureHalo && draw.reflectionMaterial != m_selectedTextureHalo)
        return;
      matching.push_back(draw);
    };

    for (const auto &draw : m_draws)
      collect(draw);
    for (const auto &entry : m_retained) {
      if (!entry.visible || !entry.placed || entry.description.hidden || entry.description.halo ||
          entry.description.maskSource)
        continue;
      for (const auto &draw : entry.records)
        collect(draw);
    }
    if (!matching.empty())
      appendHalo(halo, std::move(matching));
  }
} // namespace remix
