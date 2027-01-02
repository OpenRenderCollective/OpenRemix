#include "pathtrace/gpu.h"
#include "runtime/pipelines.h"
#include <algorithm>

namespace remix {
  using namespace trace::detail;

  // Variants specialize split lighting, a dispatch's role (separate indirect
  // pass, sparse launches, ray profile) and the shadow early-out setting: each
  // is a 20-45 s compile, so only those stay variants, and the ones the
  // settings select are prewarmed (prewarmLightingVariants). The light
  // sampler's structure (local lights, guiding, the small set, resampling) and
  // the remaining switches travel as push constants (bindTrace): as variants
  // they trimmed code, not registers or spills, and a scene's lights recompiled
  // every stage. Variants are lazy, cached, and share the source pipeline's
  // fence/layout lifetime.
  VkPipeline PathTracer::Gpu::selectLightingPipeline(VkPipeline pipeline, bool combinedDirect, bool separateIndirect,
                                                     uint32_t sparse, uint32_t primaryRole, bool general) {
    selectedLightingKey = UINT32_MAX;
    selectedFeatures = defaultFeatures;
    selectedLayout = layout;
    auto found = lightingPipelines.find(pipeline);
    if (found == lightingPipelines.end())
      return separateIndirect || sparse ? VK_NULL_HANDLE : pipeline;
    auto &source = found->second;
    selectedLayout = source.layout;
    // The small set's sampler costs a transparency pass 255 registers: only
    // the opaque (guiding-capable) passes take it.
    const bool smallSet = localIlluminationActive && source.supportsGuiding && lightBvh.nodes().size() >= 3 &&
                          lightBvh.nodes().size() <= 7;
    const bool guided = localGuidingActive && source.supportsGuiding;
    const bool resampling = localResamplingActive && source.supportsGuiding;
    const bool split = splitLightingActive && source.supportsSplit && !combinedDirect;
    const bool angular = localIlluminationActive && localAngularActive && source.supportsGuiding;
    const bool firstHit = localFirstHitActive && source.supportsGuiding && source.preferFirstHit;
    const bool roulette = rouletteActive && source.supportsRoulette;
    // rtx.native.pathtrace.shadowEarlyOut; off keeps the existing variants.
    const bool earlyOut = shadowEarlyOutActive;
    selectedFeatures = (decalMaterialsActive ? featureDecals : 0u) | (roulette ? featureRoulette : 0u) |
                       (pbrReuse.active ? featurePbrReuse : 0u) | (angular ? featureAngularEmitters : 0u) |
                       (firstHit ? featureFirstOpaqueHit : 0u) | (localIlluminationActive ? featureLocalLights : 0u) |
                       (guided ? featureLocalGuiding : 0u) | (smallSet ? featureSmallSet : 0u) |
                       (resampling ? featureResampling : 0u);
    // Combined mode also uses the split opaque pipeline in raw rendering.
    const uint32_t key = (split ? variantSplit : 0u) | (combinedDirect ? variantCombinedDirect : 0u) |
                         (rayProfile.path ? variantProfile : 0u) | (separateIndirect ? variantSeparateIndirect : 0u) |
                         (earlyOut ? variantEarlyOut : 0u) | sparse << variantSparseShift |
                         (primaryRole == 1   ? variantPrimaryProducer
                          : primaryRole == 2 ? variantPrimaryConsumer
                                             : 0u) |
                         source.baseQueues;
    // A split primary launch has no stand-in: the caller keeps what it had.
    const bool roleOnly = sparse || primaryRole || (separateIndirect && !source.baseSeparateIndirect);
    const uint32_t baseKey = source.baseQueues | (source.baseEarlyOut ? variantEarlyOut : 0u) |
                             (source.baseSeparateIndirect ? variantSeparateIndirect : 0u) |
                             (source.baseNoSubsurface ? variantNoSubsurface : 0u) |
                             (source.baseNoDisplacement ? variantNoDisplacement : 0u);
    selectedLightingKey = key;
    // What the source leaves out the scene lacks as well: it will do.
    if (const uint32_t out = baseKey & (variantNoSubsurface | variantNoDisplacement);
        general && (key | out) == baseKey && (out & ~leanLighting) == 0) {
      selectedLightingKey = baseKey;
      return pipeline;
    }
    // A scene without paint, subsurface scattering or displacement takes the
    // role's lean variant (or the base pipeline itself when it already matches).
    if (leanLighting) {
      const uint32_t leanKey = key | leanLighting;
      if (leanKey == baseKey) {
        selectedLightingKey = baseKey;
        return pipeline;
      }
      auto &[variant, attempted] = source.specialized[leanKey];
      if (!attempted && sequence >= source.retryAt[leanKey]) {
        attempted = true;
        const auto result = requestLightingVariant(source, leanKey, &variant, false);
        if (result == VK_NOT_READY) {
          attempted = false;
          source.retryAt[leanKey] = sequence + LightingPipeline::retryFrames;
        } else if (result == VK_ERROR_DEVICE_LOST)
          throw result;
      }
      if (variant) {
        selectedLightingKey = leanKey;
        return variant;
      }
      // While the lean variant is compiling, reuse an existing full variant or
      // the base pipeline without also launching a throwaway full compile.
      if (!attempted) {
        if (key == baseKey)
          return pipeline;
        if (const auto full = source.specialized.find(key); full != source.specialized.end() && full->second.first)
          return full->second.first;
        return roleOnly ? VK_NULL_HANDLE : pipeline;
      }
    }
    // The source itself: its own early-out, indirect and feature specializations.
    if (key == baseKey)
      return pipeline;
    auto &[variant, attempted] = source.specialized[key];
    if (!attempted && sequence >= source.retryAt[key]) {
      attempted = true;
      const auto result = requestLightingVariant(source, key, &variant, false);
      if (result == VK_NOT_READY) {
        attempted = false;
        source.retryAt[key] = sequence + LightingPipeline::retryFrames;
        // A consumer source stands in for its own variants (plain sampling);
        // a producer-dependent role without one has no fallback.
        return roleOnly ? VK_NULL_HANDLE : pipeline;
      }
      // A failed specialization keeps the source pipeline (below).
      if (result == VK_ERROR_DEVICE_LOST)
        throw result;
    }
    // A split consumer must never silently execute the inline fallback after
    // its producer has run (duplicate tracing and cache/profile side effects).
    if (roleOnly && !variant)
      return VK_NULL_HANDLE;
    return variant ? variant : pipeline;
  }

  VkResult PathTracer::Gpu::requestLightingVariant(LightingPipeline &source, uint32_t key, VkPipeline *out,
                                                   bool prefetch) {
    VkShaderModuleCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = source.bytes, .pCode = source.code};
    VkShaderModule module{};
    auto result = pipeline::createShaderModule(device, &ci, nullptr, &module);
    if (result != VK_SUCCESS)
      return result;
    const auto bit = [key](uint32_t mask) { return VkBool32((key & mask) != 0); };
    const VkBool32 enabled[] = {VkBool32(source.supportsGuiding),
                                bit(variantSplit),
                                bit(variantProfile),
                                bit(variantSeparateIndirect),
                                bit(variantEarlyOut),
                                (key >> variantSparseShift) & 3u,
                                !bit(variantNoPaint),
                                !bit(variantNoSubsurface),
                                bit(variantPrimaryProducer)   ? 1u
                                : bit(variantPrimaryConsumer) ? 2u
                                                              : 0u,
                                bit(variantLocalQueue),
                                bit(variantPeelQueue),
                                !bit(variantNoDisplacement)};
    const VkSpecializationMapEntry entries[] = {{1, 0, sizeof(VkBool32)},
                                                {4, sizeof(VkBool32), sizeof(VkBool32)},
                                                {7, 2 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {9, 3 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {12, 4 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {13, 5 * sizeof(VkBool32), sizeof(uint32_t)},
                                                {14, 6 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {15, 7 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {16, 8 * sizeof(VkBool32), sizeof(uint32_t)},
                                                {17, 9 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {18, 10 * sizeof(VkBool32), sizeof(VkBool32)},
                                                {19, 11 * sizeof(VkBool32), sizeof(VkBool32)}};
    const VkSpecializationInfo specialization{12, entries, sizeof(enabled), enabled};
    const VkComputePipelineCreateInfo create{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                             .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                       .module = module,
                                                       .pName = "main",
                                                       .pSpecializationInfo = &specialization},
                                             .layout = source.layout};
    if (prefetch)
      pipeline::prefetchComputePipelines(device, 1, &create, true);
    else
      result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &create, nullptr, out);
    pipeline::destroyShaderModule(device, module, nullptr);
    return result;
  }

  void PathTracer::Gpu::prewarmLightingVariants(LightingPipeline &source, bool everyRole) {
    const auto &o = lightingOptions;
    const uint32_t baseFeatures =
        (source.baseNoSubsurface ? variantNoSubsurface : 0u) | (source.baseNoDisplacement ? variantNoDisplacement : 0u);
    const uint32_t base = source.baseQueues | (source.baseEarlyOut ? variantEarlyOut : 0u) |
                          (source.baseSeparateIndirect ? variantSeparateIndirect : 0u) | baseFeatures;
    const uint32_t earlyOut = (o.shadowEarlyOut ? variantEarlyOut : 0u) |
                              (source.baseSeparateIndirect ? variantSeparateIndirect : 0u) | source.baseQueues;
    // The split direct pass runs split, or combined in mode 3; the opaque
    // passes split when the scene has emissive lights. Another configuration's
    // pipelines take every role only when split lighting can be reached.
    std::vector<uint32_t> roles{0u};
    if (everyRole && source.supportsSplit)
      roles = source.splitDirect ? std::vector<uint32_t>{variantSplit, variantCombinedDirect}
                                 : std::vector<uint32_t>{0u, variantSplit};
    else if (source.supportsSplit && o.separateLocalLighting != 0 && (o.emissiveLights || o.restir))
      roles = source.splitDirect
                  ? std::vector<uint32_t>{o.separateLocalLighting == 3 ? variantCombinedDirect : variantSplit}
                  : std::vector<uint32_t>{0u, variantSplit};
    // Prewarm the current scene's lean feature mask (or the base pipeline's
    // feature mask before a scene has been seen). Another configuration's
    // stages, compiled in case the user switches to it, only as they are.
    const uint32_t featureMask = leanLighting && !prewarmingLighting ? leanLighting : baseFeatures;
    auto schedule = [&](uint32_t key) {
      if (key == base)
        return;
      auto &[variant, attempted] = source.specialized[key];
      if (variant || attempted)
        return;
      VkPipeline none{};
      requestLightingVariant(source, key, &none, true);
    };
    const bool splitLaunches =
        !everyRole && !prewarmingLighting && o.splitPrimary && source.supportsSplitPrimary && !software;
    // (Where the stage runs as two launches, the one launch, among the longest
    // compiles, stays as it is: selectLightingPipeline's `general`.)
    for (const uint32_t role : roles)
      if (!splitLaunches || role || featureMask == baseFeatures)
        schedule(earlyOut | role | featureMask);
    // Prefetch the active configuration's splitPrimary producer/consumer on
    // idle workers during preparation so Frame 1 hits them immediately.
    if (splitLaunches) {
      schedule(earlyOut | variantPrimaryProducer | featureMask);
      schedule(earlyOut | variantPrimaryConsumer | featureMask);
    }
  }

  void PathTracer::Gpu::bindTrace(VkCommandBuffer command, VkPipeline pipeline, VkPipelineLayout pipelineLayout,
                                  uint32_t features) {
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdPushConstants(command, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, featuresOffset, sizeof(features),
                       &features);
  }

  void PathTracer::Gpu::forgetLightingPipeline(VkPipeline pipeline) {
    const auto found = lightingPipelines.find(pipeline);
    if (found == lightingPipelines.end())
      return;
    for (const auto &[key, variant] : found->second.specialized)
      if (variant.first)
        pipeline::destroyPipeline(device, variant.first, nullptr);
    lightingPipelines.erase(found);
  }
} // namespace remix
