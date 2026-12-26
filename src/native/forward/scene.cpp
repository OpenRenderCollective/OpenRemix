#include "forward/bake/styles.h"
#include "forward/gpu.h"
#include "forward/light_response.h"
#include "forward/material.h"
#include "forward/mixed/publication.h"
#include "forward/viewmodel/lighting.h"
#include "forward/probes/capture_dump.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace remix::forward {
  const Bounds &Renderer::Gpu::frozenShadowBounds() {
    const auto &source = shadowPlanner.source();
    if (!source) {
      staticBounds = {};
      staticBoundsSource.reset();
    } else if (staticBoundsSource.lock() != source) {
      Bounds next;
      for (const auto &draw : source->draws) {
        if (!accepts(draw) || (draw.indexCount == 0 && draw.surface->indices.empty()))
          continue;
        next.merge(transformBounds(geometry(draw)->bounds, draw.model));
      }
      staticBounds = next;
      staticBoundsSource = source;
    }
    return staticBounds;
  }
  void Renderer::Gpu::recordChartHighlights(VkCommandBuffer command, Frame &frame, VkDeviceSize offset,
      const std::shared_ptr<const std::vector<uint32_t>> &payload) {
    const VkDeviceSize bytes = payload->size() * sizeof(uint32_t);
    ensure(frame.chartHighlightUpload, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (frame.chartHighlightPayload != payload) {
      frame.chartHighlightOffset = VK_WHOLE_SIZE;
      frame.chartHighlightUpload->write(payload->data(), bytes);
      frame.chartHighlightPayload = payload;
    }

    if (!frame.chartHighlightCopy) {
      const VkEventCreateInfo event{.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
      // Failure to allocate the marker keeps the ordinary copy path.
      if (vkCreateEvent(device, &event, nullptr, &frame.chartHighlightCopy) != VK_SUCCESS)
        frame.chartHighlightCopy = VK_NULL_HANDLE;
    }
    // This slot's fence has completed. Check the marker once per upload to
    // distinguish a submitted copy from a discarded command buffer.
    if (frame.chartHighlightCopy && frame.chartHighlightOffset == offset) {
      if (!frame.chartHighlightReady) {
        const auto status = vkGetEventStatus(device, frame.chartHighlightCopy);
        if (status != VK_EVENT_SET && status != VK_EVENT_RESET) throw status;
        frame.chartHighlightReady = status == VK_EVENT_SET;
      }
      if (frame.chartHighlightReady) return;
    }
    if (frame.chartHighlightCopy) check(vkResetEvent(device, frame.chartHighlightCopy));
    const VkBufferCopy copy{0, offset, bytes};
    vkCmdCopyBuffer(command, frame.chartHighlightUpload->handle, frame.clusters->handle, 1, &copy);
    const VkBufferMemoryBarrier ready{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = frame.clusters->handle, .offset = offset, .size = bytes};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, nullptr, 1, &ready, 0, nullptr);
    if (frame.chartHighlightCopy) {
      vkCmdSetEvent(command, frame.chartHighlightCopy, VK_PIPELINE_STAGE_TRANSFER_BIT);
      frame.chartHighlightOffset = offset;
      frame.chartHighlightReady = false;
    }
  }
  void Renderer::Gpu::prepareMaterialDescriptors(VkCommandBuffer command, RasterRenderer &resources, Frame &frame) {
    static const bool reuse = std::getenv("REMIX_DEBUG_FORWARD_RESIDENT_MATERIALS") != nullptr;
    constexpr uint32_t maxResidentSets = 4096;
    const uint32_t capacity = reuse ? std::min(frame.poolCapacity, maxResidentSets) : 0;
    if (capacity > frame.residentMaterials.size()) {
      const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, capacity * materialTextureCount};
      const VkDescriptorPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
          .maxSets = capacity, .poolSizeCount = 1, .pPoolSizes = &size};
      std::vector<ResidentMaterialSet> sets(capacity);
      VkDescriptorPool pool = VK_NULL_HANDLE;
      if (vkCreateDescriptorPool(device, &info, nullptr, &pool) == VK_SUCCESS) {
        if (frame.residentMaterialPool) vkDestroyDescriptorPool(device, frame.residentMaterialPool, nullptr);
        frame.residentMaterialPool = pool;
        frame.residentMaterials = std::move(sets);
      }
    }
    auto &counts = statistics.materialBindings;
    counts = {};
    const auto sampledGeneration = resources.sampledResourceGeneration();
    struct MaterialBinding {
      VkDescriptorSet set;
      uint64_t alphaSampler;
    };
    std::unordered_map<const scene::Material *, MaterialBinding> materials;
    constexpr uint32_t batchSize = 32;
    std::array<MaterialImages, batchSize> textures;
    std::array<VkWriteDescriptorSet, batchSize> writes;
    std::array<ResidentMaterialSet *, batchSize> updated;
    uint32_t pending = 0;
    auto flush = [&] {
      if (!pending) return;
      vkUpdateDescriptorSets(device, pending, writes.data(), 0, nullptr);
      counts.writes += pending;
      for (uint32_t i = 0; i < pending; ++i)
        if (auto *set = updated[i]) {
          set->images = textures[i];
          set->sampledGeneration = sampledGeneration;
        }
      pending = 0;
    };
    for (auto *commands : {&frame.commands, &frame.staticCommands, &frame.terrainCommands,
                           &frame.waterCommands, &frame.viewModelCommands, &frame.viewModelCasters})
      for (auto &draw : *commands) {
        if (!draw.needsMaterial) continue;
        const auto &material = draw.source.material;
        const auto [entry, inserted] = materials.try_emplace(material.get());
        if (inserted) {
          const uint32_t index = counts.unique++;
          auto *resident = index < frame.residentMaterials.size() ? &frame.residentMaterials[index] : nullptr;
          if (resident && !resident->set) {
            const VkDescriptorSetAllocateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = frame.residentMaterialPool, .descriptorSetCount = 1, .pSetLayouts = &materialLayout};
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(device, &info, &set) == VK_SUCCESS) {
              resident->set = set;
              ++counts.allocations;
            } else {
              resident = nullptr;
            }
          }
          VkDescriptorSet set;
          if (resident) set = resident->set;
          else {
            set = allocate(frame, materialLayout);
            ++counts.allocations;
          }
          const auto fallback = resources.sampledMaterial(material, command);
          entry->second = {set, std::bit_cast<uint64_t>(fallback.sampler)};
          auto sample = [&](const std::shared_ptr<scene::Texture> &texture) {
            return texture ? resources.sampledTexture(material, texture, command) : fallback;
          };
          textures[pending] = {fallback, sample(material->normalTexture), sample(material->roughnessTexture),
                               sample(material->metallicTexture), sample(material->emissionTexture)};
          const auto sameImage = [](const VkDescriptorImageInfo &a, const VkDescriptorImageInfo &b) {
            return a.sampler == b.sampler && a.imageView == b.imageView && a.imageLayout == b.imageLayout;
          };
          if (resident && resident->sampledGeneration == sampledGeneration &&
              std::equal(textures[pending].begin(), textures[pending].end(), resident->images.begin(), sameImage)) {
            ++counts.reused;
          } else {
            // The material layout uses consecutive, identical sampler bindings.
            writes[pending] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = set,
                               .descriptorCount = materialTextureCount,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = textures[pending].data()};
            updated[pending] = resident;
            if (++pending == batchSize) flush();
          }
        }
        draw.material = entry->second.set;
        draw.alphaSampler = entry->second.alphaSampler;
      }
    flush();
  }

  void Renderer::Gpu::prepareFrame(VkCommandBuffer command, RasterRenderer &resources, double seconds,
                                   const lighting::Plan &lightingPlan) {
    // Baking and all receiver decisions consume the same frame request.
    // Keep these values outside receiver/light loops and callback work.
    const bool bakedReceivers = lightingPlan.bakedReceivers;
    const bool selectedMixedLights = lightingPlan.selectedMixedLights;
    Statistics::CpuRecording::Preparation cpu;
    auto began = std::chrono::steady_clock::now();
    auto step = [&](double &milliseconds) {
      const auto now = std::chrono::steady_clock::now();
      milliseconds = std::chrono::duration<double, std::milli>(now - began).count();
      began = now;
    };
    auto &frame = frames[slot];
    normalPoseSource = nullptr;
    const auto camera = resources.camera();
    const ClipFrustum cameraFrustum(camera);
    statistics.boundReflectionDraws = statistics.unresolvedReflectionDraws = 0;
    const auto sun = resources.light();
    frame.commands.clear();
    frame.visibleOpaqueRanges = 0;
    frame.visibleOpaqueBounds = 0;
    frame.probeVisibility.reset();
    frame.staticCommands.clear();
    frame.terrainCommands.clear();
    frame.waterCommands.clear();
    frame.viewModelCommands.clear();
    frame.viewModelCasters.clear();
    frame.viewModelScene = VK_NULL_HANDLE;
    frame.waterComposed = false;
    frame.waterMedium = false;
    auto &sources = sourceLightScratch;
    resources.copySphereLights(sources);
    std::sort(sources.begin(), sources.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    auto &ranges = lightRangeScratch;
    ranges.clear();
    ranges.reserve(sources.size());
    for (const auto &light : sources)
      ranges.push_back(localLightRange(light, options.lightCutoff));
    const auto publishedBake = baking->volume();
    std::vector<uint32_t> capturedLights(sources.size(), mixed::none);
    std::vector<uint8_t> fallbackShadows;
    if (publishedBake && publishedBake->mixedLights)
      for (uint32_t i = 0; i < sources.size(); ++i) {
        const auto &bindings = *publishedBake->mixedLights;
        const auto captured = bindings.match(sources[i]);
        capturedLights[i] = captured;
        // Incoming-only GI can retain baked direct ownership; analytic-only
        // receivers keep ordinary shadow priority.
        if (techniquePlan.bakedAttribution() && captured != mixed::none && bindings.bakedDiffuse(captured) &&
            !bindings.retainsVisibility(captured)) {
          if (fallbackShadows.empty()) fallbackShadows.resize(sources.size());
          fallbackShadows[i] = 1;
        }
      }
    const auto eye = transformPoint(scene::inverse(resources.view()), {0, 0, 0});
    shadowSelection = shadowPlanner.update(sources, eye, options.localShadows ? options.localShadowLights : 0,
                                           options.lightCutoff, options.localShadowDistance,
                                           options.sceneScale, resources.bakeScene(), seconds,
                                           options.localShadowFade, fallbackShadows, ranges);
    const auto bindings = publishedBake ? publishedBake->mixedLights : nullptr;
    if (highlightSource.lock() != bindings) {
      highlightSelection.reset();
      highlightSource = bindings;
    }
    std::vector<bake::StyleScale> liveStyles;
    std::array<uint8_t, 128> groupedStyles{};
    if (publishedBake && publishedBake->styledLighting && bindings) {
      liveStyles = bake::styleScales(*bindings->source, sources);
      for (const auto &scale : liveStyles)
        if (scale.status == bake::StyleStatus::Ready &&
            std::binary_search(publishedBake->groupedStyles.begin(), publishedBake->groupedStyles.end(), scale.style))
          groupedStyles[scale.style] = 1;
    }
    const auto grouped = [&](uint32_t captured) {
      if (!techniquePlan.bakedAttribution() || !bindings || captured >= bindings->source->lights.size()) return false;
      const auto style = bindings->source->lights[captured].style;
      return style < groupedStyles.size() && groupedStyles[style] != 0;
    };
    std::vector<float> highlightWeights;
    std::vector<HighlightCandidate> highlightCandidates;
    if (bakedReceivers && bindings) {
      // Captured indices distinguish emitters even when the adapter shares IDs.
      // Merge repeated submissions of the same captured emitter before selection.
      std::vector<float> priorities(bindings->source->lights.size(), 0);
      for (uint32_t i = 0; i < sources.size(); ++i) {
        const auto captured = capturedLights[i];
        if (captured == mixed::none || (!bindings->bakedDiffuse(captured) && !grouped(captured)) ||
            !bindings->retainsVisibility(captured) || bindings->source->lights[captured].bakeHint ==
                REMIXAPI_LIGHT_BAKING_REQUIRE_MIXED_EXT) continue;
        const auto &source = sources[i];
        const float range = ranges[i].influence;
        if (!std::isfinite(range) || range <= 0) continue;
        Vec3 delta;
        for (uint32_t c = 0; c < 3; ++c) delta[c] = eye[c] - source.position[c];
        const float priority = range * range / std::max(dot(delta, delta), 1e-6f);
        priorities[captured] = std::max(priorities[captured], priority);
      }
      highlightWeights.resize(priorities.size(), -1);
      for (uint32_t i = 0; i < priorities.size(); ++i)
        if (priorities[i] > 0) highlightCandidates.push_back({i, priorities[i]});
    }
    for (const auto &highlight : highlightSelection.update(highlightCandidates,
             options.bakedHighlightLights, seconds, options.bakedHighlightFade))
      highlightWeights[highlight.key] = highlight.value;
    step(cpu.selection);
    const auto &sceneDraws = resources.draws();
    auto &draws = drawScratch;
    draws.clear();
    draws.reserve(sceneDraws.size());
    static const bool retainDrawUploads = std::getenv("REMIX_DEBUG_FORWARD_RETAIN_DRAW_UPLOADS") != nullptr;
    static const bool reuseRetained = retainDrawUploads ||
        std::getenv("REMIX_DEBUG_FORWARD_PREPARED_RETAINED_DRAWS") != nullptr;
    constexpr size_t maxPreparedDraws = 8192;
    if (reuseRetained)
      preparedRetainedDraws.resize(std::min(sceneDraws.size(), maxPreparedDraws));
    auto &uploadStamps = drawUploadScratch;
    uploadStamps.clear();
    if (retainDrawUploads) uploadStamps.reserve(preparedRetainedDraws.size());
    std::vector<water::MaterialData> waterMaterials;
    Bounds casters;
    const auto *surfaces = publishedBake ? publishedBake->surfaces.get() : nullptr;
    const bool sharedCasterSource = surfaces && &surfaces->source() == shadowPlanner.source().get();
    auto append = [&](const scene::Draw &draw, std::vector<Command> &commands, bool staticOnly, bool liquid = false,
                      const ClipFrustum *casterFrustum = nullptr, PreparedRetainedDraw *prepared = nullptr) {
      if (!(liquid ? water::accepts(draw) : accepts(draw) ||
            (!staticOnly && (acceptsSurfaceLayer(draw) || acceptsViewModel(draw)))))
        return;
      const uint32_t count = draw.indexCount ? draw.indexCount : uint32_t(draw.surface->indices.size());
      if (!count)
        return;
      Command out;
      out.source = draw;
      out.index = uint32_t(draws.size());
      out.count = count;
      if (prepared && prepared->version == draw.retainedDrawVersion &&
          prepared->instance == draw.instanceIndex && prepared->surface == draw.surfaceIndex) {
        out.geometry = prepared->geometry.lock();
        if (out.geometry) {
          out.worldBounds = prepared->worldBounds;
          ++cpu.retainedDrawsReused;
        }
      }
      if (!out.geometry) {
        out.geometry = geometry(draw);
        out.worldBounds = transformBounds(out.geometry->bounds, draw.model);
        if (prepared) {
          *prepared = {draw.retainedDrawVersion, draw.instanceIndex, draw.surfaceIndex,
                       out.geometry, out.worldBounds, std::nullopt};
          ++cpu.retainedDrawsPrepared;
        }
      }
      if (casterFrustum && !casterFrustum->intersects(out.worldBounds)) return;
      out.cameraVisible = !staticOnly && draw.rasterVisible && cameraFrustum.intersects(out.worldBounds);
      const bool surfaceLayer = &commands == &frame.terrainCommands;
      if (surfaces && !staticOnly && !liquid && !draw.viewModel && (!surfaceLayer || out.cameraVisible))
        out.lightmap = surfaces->find(draw);
      if (out.cameraVisible && &commands == &frame.commands) {
        frame.visibleOpaqueRanges += std::max(size_t(1), out.receiverRuns().size());
        frame.visibleOpaqueBounds += out.worldBounds.valid;
      }
      // A non-receiver-only chart match already verified this frozen draw.
      // Derived decal receivers never prove that a draw is a frozen caster.
      const bool mappedCaster = sharedCasterSource && out.lightmap &&
                                !surfaces->source().receiverOnly(out.lightmap->draw);
      out.captured = !liquid && !draw.viewModel && (staticOnly || mappedCaster || shadowPlanner.captured(draw));
      out.needsMaterial = out.cameraVisible || staticOnly || draw.viewModel ||
                          (!liquid && !surfaceLayer && !out.captured);
      if (!liquid && !draw.viewModel) casters.merge(out.worldBounds);
      if (liquid && out.cameraVisible) {
        out.waterIndex = uint32_t(waterMaterials.size());
        waterMaterials.push_back(water::materialData(*draw.material, seconds));
      }
      // Keep the table indices stable for the depth batch. Invisible sources
      // remain in its immutable geometry, but emit no indices this frame.
      if (!out.needsMaterial) {
        draws.emplace_back();
      } else if (prepared) {
        if (!prepared->material) prepared->material = materialData(draw, seconds);
        // Reflection and lightmap flags below are frame-specific.
        draws.push_back(*prepared->material);
      } else {
        draws.push_back(materialData(draw, seconds));
      }
      if (retainDrawUploads && uploadStamps.size() < maxPreparedDraws) {
        DrawUploadStamp stamp;
        stamp.empty = !out.needsMaterial;
        if (prepared && out.needsMaterial) {
          stamp.version = draw.retainedDrawVersion;
          stamp.instance = draw.instanceIndex;
          stamp.surface = draw.surfaceIndex;
        }
        uploadStamps.push_back(stamp);
      }
      if (!liquid && !staticOnly) {
        const auto binding = resources.materialReflection(draw.reflectionMaterial);
        if (binding.volumeId) {
          const auto layer = reflectionLayer(binding.sceneId, binding.volumeId);
          draws.back().maps[0] |= layer << reflectionLayerShift;
          if (layer) ++statistics.boundReflectionDraws;
          else ++statistics.unresolvedReflectionDraws;
        }
      }
      out.opaqueDepth = alphaComparison(draw) == VK_COMPARE_OP_ALWAYS;
      out.unconditionalCoverage = out.opaqueDepth &&
          (draw.cameraCull & REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT) == 0;
      commands.push_back(std::move(out));
    };
    for (size_t i = 0; i < sceneDraws.size(); ++i) {
      const auto &draw = sceneDraws[i];
      const bool liquid = waterPass && water::accepts(draw);
      auto &commands = liquid ? frame.waterCommands : draw.viewModel ? frame.viewModelCommands
                                : acceptsSurfaceLayer(draw) ? frame.terrainCommands : frame.commands;
      PreparedRetainedDraw *prepared = nullptr;
      if (i < preparedRetainedDraws.size() && &commands == &frame.commands &&
          draw.retainedDrawVersion && draw.classification == REMIXAPI_INSTANCE_STATIC_EXT &&
          !draw.surface->bonesPerVertex && !draw.mesh->updateStream && !draw.scrolling() && !draw.material->fps)
        prepared = &preparedRetainedDraws[i];
      append(draw, commands, false, liquid, nullptr, prepared);
    }
    if (!frame.viewModelCommands.empty()) viewModelTarget->ensure();
    const uint32_t capturedCasters = uint32_t(std::count_if(frame.commands.begin(), frame.commands.end(),
        [](const auto &draw) { return draw.captured; }));
    static const bool disableShadowCoverage = std::getenv("REMIX_DEBUG_DISABLE_SHADOW_COVERAGE") != nullptr;
    auto emptyMovingShadows = shadowSelection.active;
    std::array<shadows::Coverage, shadows::maximumLights> movingCoverage;
    movingCoverage.fill(shadows::emptyCoverage());
    using LocalProjections = std::array<shadows::CoverageProjection, shadows::faces>;
    std::array<std::optional<LocalProjections>, shadows::maximumLights> movingProjections;
    std::array<uint32_t, shadows::maximumLights> activeSlotStorage;
    uint32_t activeSlotCount = 0;
    for (uint32_t slot = 0; slot < shadows::maximumLights; ++slot)
      if (shadowSelection.active[slot]) activeSlotStorage[activeSlotCount++] = slot;
    const auto activeShadowSlots = std::span(activeSlotStorage).first(activeSlotCount);
    // Keep moving caster selection independent of camera visibility. Reuse
    // the ordered radial candidates for coverage, cache keys and all six faces.
    for (auto &casters : frame.movingLocalCasters) casters.clear();
    if (!activeShadowSlots.empty() && capturedCasters != frame.commands.size())
      for (uint32_t i = 0; i < frame.commands.size(); ++i) {
        const auto &draw = frame.commands[i];
        if (draw.captured) continue;
        for (uint32_t lightSlot : activeShadowSlots) {
          const auto &view = shadowSelection.views[lightSlot];
          if (!shadows::intersects(draw.worldBounds, view)) continue;
          auto &candidates = frame.movingLocalCasters[lightSlot];
          candidates.push_back(i);
          emptyMovingShadows[lightSlot] = false;
          if (disableShadowCoverage) continue;
          auto &coverage = movingCoverage[lightSlot];
          if (candidates.size() == 1) {
            shadows::includeCoverage(coverage, draw.worldBounds, view);
          } else {
            auto &projections = movingProjections[lightSlot];
            if (!projections)
              projections.emplace(shadows::coverageProjections(view.matrices, view.nearPlane));
            for (uint32_t face = 0; face < shadows::faces; ++face)
              (*projections)[face].include(coverage[face], draw.worldBounds);
          }
        }
      }
    // Complete frozen bounds still fit the cascades even when no static draw
    // descriptors or material records need preparing for this frame.
    if (options.shadows && sun.isDistant)
      casters.merge(frozenShadowBounds());
    step(cpu.draws);
    auto &data = frame.data;
    data = {};
    data.movingShadowCoverage = movingCoverage;
    statistics.activeStyledGroups = 0;
    if (const auto &volume = baking->volume(); volume && volume->styledLighting && volume->mixedLights) {
      for (const auto &scale : liveStyles)
        if (scale.status == bake::StyleStatus::Ready) {
          data.styleScales[scale.style / 4][scale.style % 4] = scale.value;
          statistics.activeStyledGroups += uint32_t(scale.value != 0);
        }
      if (statistics.activeStyledGroups == 0) data.clusterInfo[3] |= inactiveLightStylesFlag;
    }
    if (baking->volume()) {
      data.occlusion = baking->volume()->occlusionParameters;
      data.clusterInfo[2] = baking->volume()->surfaceDirectOffset;
    }
    data.camera = camera;
    const auto inverseCamera = scene::inverse(data.camera);
    data.view = resources.view();
    // The shared camera already includes Vulkan framebuffer Y. Reconstruction
    // from gl_FragCoord must invert that same projection, without flipping it
    // back to the host convention (which mirrors sky, water and screen rays).
    data.inverseProjection = scene::inverse(resources.projection());
    const auto position = transformPoint(scene::inverse(data.view), {0, 0, 0});
    std::copy(position.begin(), position.end(), data.cameraPosition.begin());
    const auto direction = normalized({sun.direction[0], sun.direction[1], sun.direction[2]});
    std::copy(direction.begin(), direction.end(), data.sunDirection.begin());
    std::copy_n(sun.radiance, 3, data.sunRadiance.begin());
    if (const auto &volume = baking->volume(); volume && options.shadows && matchesSun(volume->sun, sun))
      data.sunDirection[3] = 1; // lightmap/probe receivers may use matching static visibility
    data.sunRadiance[3] = std::sin(sun.angularDiameterDegrees * .008726646259971648f);
    data.ambientExposure = {options.ambient, options.ambient, options.ambient, options.exposure};
    const auto range = depthRangeFromInverseProjection(data.inverseProjection);
    data.depth = {range.nearPlane, range.farPlane,
                  float(clusterSlices) / std::log(range.farPlane / range.nearPlane), range.sign};
    const uint32_t x = std::max(1u, (extent.width + 63) / 64), y = std::max(1u, (extent.height + 63) / 64);
    data.grid = {x, y, clusterSlices, x * y * clusterSlices};
    const auto cascades =
        shadowCascades(inverseCamera, data.view, range, direction, casters,
                       options.shadowDistance / options.sceneScale, options.shadowResolution);
    data.shadows = cascades.matrices;
    data.splits = cascades.splits;
    // A second view (XR's other eye) samples the first's cascades: the maps
    // are drawn once a frame and both eyes see the same shadows.
    if (view != 0) {
      data.shadows = primaryShadows;
      data.splits = primarySplits;
    } else {
      primaryShadows = data.shadows;
      primarySplits = data.splits;
    }
    if (!disableShadowCoverage && options.shadows && sun.isDistant) {
      data.clusterInfo[3] |= movingSunCoverageFlag;
      data.movingSunCoverage.fill({1, 1, -1, -1});
      if (capturedCasters != frame.commands.size()) {
        const auto projections = shadows::coverageProjections(data.shadows);
        for (const auto &draw : frame.commands)
          if (!draw.captured)
            for (uint32_t cascade = 0; cascade < cascadeCount; ++cascade)
              projections[cascade].include(data.movingSunCoverage[cascade], draw.worldBounds);
      }
    }
    auto &lights = lightScratch;
    auto &bakedLights = bakedLightScratch;
    auto &probeLights = probeLightScratch;
    probeLights.clear();
    lights.clear();
    lights.reserve(sources.size());
    bakedLights.clear();
    data.localSettings = {
        float(options.localShadowResolution), options.localShadowBias / options.sceneScale,
        options.shadowBias / options.sceneScale,
        float(options.baking.directDiffuse && baking->volume() && baking->volume()->directDiffuse)};
    for (uint32_t i : activeShadowSlots) {
      const auto &view = shadowSelection.views[i];
      data.localPositions[i] = {view.position[0], view.position[1], view.position[2], view.farPlane};
      std::copy(view.matrices.begin(), view.matrices.end(), data.localShadows.begin() + i * shadows::faces);
    }
    static const bool selectiveDirect = [] {
      const auto value = std::getenv("REMIX_DEBUG_DIRECT_FETCH");
      return !value || std::strcmp(value, "0") != 0;
    }();
    const bool selectDirectOwners = selectiveDirect && bindings && techniquePlan.bakedAttribution() &&
        std::any_of(bindings->directLighting.lights.begin(), bindings->directLighting.lights.end(),
                    bake::aggregatesDiffuse);
    std::vector<uint8_t> unitDirectNeeded(selectDirectOwners ? bindings->source->lights.size() : 0);
    statistics.analyticLights = statistics.aggregateLights = statistics.selectedAggregateLights = 0;
    statistics.requiredMixedLights = 0;
    statistics.selectedHighlightLights = statistics.selectedMixedShadowLights = 0;
    const float clusterRadiusScale = viewRadiusScale(data.view);
    for (uint32_t sourceIndex = 0; sourceIndex < sources.size(); ++sourceIndex) {
      const auto &source = sources[sourceIndex];
      const auto [radius, fadeRange] = ranges[sourceIndex];
      if (!std::isfinite(radius) || radius <= 0)
        continue;
      LightData light;
      std::copy_n(source.position, 3, light.positionRadius.begin());
      light.positionRadius[3] = source.radius;
      std::copy_n(source.radiance, 3, light.radiance.begin());
      light.radiance[3] = float(source.triangle);
      std::copy_n(source.direction, 3, light.directionCone.begin());
      light.directionCone[3] = source.coneCos;
      light.shaping = {coneInnerCosine(source.coneCos, source.softness), source.focus, radius, 0};
      light.clusterBounds = clusterSphereBounds(data.view,
          {source.position[0], source.position[1], source.position[2]}, radius, clusterRadiusScale);
      const auto shadowSlot = shadowSelection.slots[sourceIndex];
      LightResponseInput responseInput;
      responseInput.selectedOnly = selectedMixedLights;
      responseInput.shadowSelected = shadowSlot != UINT32_MAX;
      responseInput.shadowWeight = responseInput.shadowSelected ? shadowSelection.strength[shadowSlot] : 0;
      responseInput.independentHighlights = bakedReceivers;
      const auto captured = capturedLights[sourceIndex];
      if (captured < highlightWeights.size()) responseInput.highlightWeight = highlightWeights[captured];
      if (publishedBake && publishedBake->mixedLights) {
        if (captured != mixed::none) {
          light.shaping[3] = float(captured + 1);
          const auto &bindings = *publishedBake->mixedLights;
          responseInput.aggregate = bindings.bakedDiffuse(captured) || grouped(captured);
          responseInput.bakedSurface = captured < bindings.directLighting.lights.size() &&
              bindings.directLighting.lights[captured] == bake::DirectMode::BakedSurface;
          responseInput.attributed = bindings.retainsVisibility(captured);
          responseInput.requireMixed = bindings.source->lights[captured].bakeHint ==
                                    REMIXAPI_LIGHT_BAKING_REQUIRE_MIXED_EXT;
        }
      }
      const auto response = lightResponse(responseInput);
      switch (response.mode) {
      case LightResponse::BakedSurface:
      case LightResponse::Analytic: ++statistics.analyticLights; break;
      case LightResponse::Aggregate: ++statistics.aggregateLights; break;
      case LightResponse::SelectedAggregate:
        ++statistics.selectedAggregateLights;
        statistics.selectedHighlightLights += response.highlightWeight > 0;
        statistics.selectedMixedShadowLights += responseInput.shadowSelected && responseInput.shadowWeight > 0;
        break;
      case LightResponse::BakedFallback: break;
      }
      if (response.mode != LightResponse::BakedFallback && responseInput.requireMixed)
        ++statistics.requiredMixedLights;
      if (captured < unitDirectNeeded.size())
        unitDirectNeeded[captured] |= needsUnitDirect(
            response.mode, responseInput.shadowSelected && !emptyMovingShadows[shadowSlot], responseInput.shadowWeight);
      light.corners[2][3] = float(response.mode);
      light.responseWeights[0] = response.highlightWeight;
      for (int i = 0; i < 3; ++i)
        std::copy_n(source.corners[i], 3, light.corners[i].begin());
      if (!source.triangle && radius < fadeRange)
        light.corners[2][0] = fadeRange;
      if (const auto slot = shadowSelection.slots[sourceIndex]; slot != UINT32_MAX) {
        light.corners[0][3] = float(slot + 1);
        light.corners[1][3] = 1 - shadowSelection.strength[slot];
        light.responseWeights[1] = emptyMovingShadows[slot] ? 1.f : 0.f;
        light.responseWeights[3] = disableShadowCoverage ? 0.f : 1.f;
      }
      auto &destination = response.mode == LightResponse::BakedFallback ? bakedLights :
          response.mode == LightResponse::BakedSurface ? probeLights : lights;
      destination.push_back(light);
    }
    // Sorted cluster indices let charted receivers stop before the probe-only
    // lights. The ordinary runtime prefix still includes both groups.
    if (!probeLights.empty() && lights.size() < (UINT32_MAX >> clusterChartPrefixShift))
      data.clusterInfo[3] |= (uint32_t(lights.size()) + 1) << clusterChartPrefixShift;
    lights.insert(lights.end(), probeLights.begin(), probeLights.end());
    // Append the fallback tail without reordering either group of lights.
    const uint32_t runtimeLights = uint32_t(lights.size());
    lights.insert(lights.end(), bakedLights.begin(), bakedLights.end());
    const bool chartHighlightSupport = mixed::chartHighlightsEnabled() && !techniquePlan.liveDiffuse();
    mixed::ChartHighlightWork::Table chartHighlights;
    if (chartHighlightSupport) {
      auto field = publishedBake && bakedReceivers ? publishedBake->chartHighlights : nullptr;
      chartHighlights = chartHighlightWork.prepare(std::move(field), std::span(lights).first(runtimeLights));
    }
    if (selectDirectOwners) {
      for (const auto *commands : {&frame.commands, &frame.terrainCommands})
        for (const auto &draw : *commands) {
          if (!draw.needsMaterial || !draw.lightmap) continue;
          const auto &owners = draw.lightmap->directOwners;
          if (!drawNeedsUnitDirect(owners, unitDirectNeeded)) draws[draw.index].maps[0] |= skipUnitDirect;
        }
    }
    // Zero preserves the ordinary full-list contract. Otherwise the prefix
    // contains mixed/dynamic lights; the baked tail is only an uncovered fallback.
    data.clusterInfo[1] = bakedLights.empty() ? 0 : runtimeLights + 1;
    static const bool clusterFallback = std::getenv("REMIX_DEBUG_FORWARD_UNCLUSTERED_FALLBACK") == nullptr;
    if (clusterFallback && !bakedLights.empty()) data.clusterInfo[1] |= clusteredBakedTail;
    const uint32_t clusterBuildLights =
        (data.clusterInfo[1] & clusteredBakedTail) ? uint32_t(lights.size()) : runtimeLights;
    data.target = {extent.width, extent.height, uint32_t(lights.size()),
                   uint32_t(options.shadows && sun.isDistant)};
    frame.staticSunDirty = sunMaps->update(shadowPlanner.source(), data.target[3] != 0, data.shadows);
    const bool refreshLocal = std::any_of(shadowSelection.dirty.begin(), shadowSelection.dirty.end(),
                                         [](bool dirty) { return dirty; });
    const bool refreshSun = data.target[3] && std::any_of(frame.staticSunDirty.begin(), frame.staticSunDirty.end(),
                                                         [](bool dirty) { return dirty; });
    if ((refreshLocal || refreshSun) && shadowPlanner.source())
      for (size_t i = 0; i < shadowPlanner.source()->draws.size(); ++i)
        if (!shadowPlanner.source()->receiverOnly(i))
          append(shadowPlanner.source()->draws[i], frame.staticCommands, true);
    for (auto &casters : frame.staticLocalCasters) casters.clear();
    for (uint32_t lightSlot : activeShadowSlots) {
      if (!shadowSelection.dirty[lightSlot]) continue;
      const auto &view = shadowSelection.views[lightSlot];
      auto &candidates = frame.staticLocalCasters[lightSlot];
      // Each face still checks its own frustum. Share the radial test.
      for (uint32_t i = 0; i < frame.staticCommands.size(); ++i)
        if (shadows::intersects(frame.staticCommands[i].worldBounds, view))
          candidates.push_back(i);
    }
    if (!frame.viewModelCommands.empty() && data.target[3]) {
      if (!viewModelSun) {
        viewModelSun = std::make_unique<viewmodel::SunShadow>();
        viewModelSun->initialize(physical, device, shadowPass, options.shadowResolution);
      }
      Bounds receivers;
      for (const auto &draw : frame.viewModelCommands) receivers.merge(draw.worldBounds);
      Bounds allCasters = casters;
      allCasters.merge(receivers);
      frame.viewModelProjection = viewmodel::sunProjection(receivers, allCasters, direction,
                                                           options.shadowResolution);
      frame.viewModelStaticSunDirty = viewModelSun->updateStatic(shadowPlanner.source(), frame.viewModelProjection);
      if (frame.viewModelStaticSunDirty && shadowPlanner.source()) {
        const auto &source = *shadowPlanner.source();
        const ClipFrustum casterFrustum(frame.viewModelProjection);
        for (size_t i = 0; i < source.draws.size(); ++i)
          if (!source.receiverOnly(i))
            append(source.draws[i], frame.viewModelCasters, true, false, &casterFrustum);
      }
    }
    if (probeVisibility && techniquePlan.bakedAttribution()) {
      std::vector<uint32_t> selected;
      for (uint32_t i = 0; i < runtimeLights; ++i) {
        auto &light = lights[i];
        const auto captured = uint32_t(light.shaping[3]);
        if (captured == 0 || light.corners[2][3] <= .5f) continue;
        auto found = std::find(selected.begin(), selected.end(), captured);
        if (found == selected.end()) {
          if (selected.size() == probe_batch::Cache::maximumLights) continue;
          selected.push_back(captured);
          found = selected.end() - 1;
        }
        light.responseWeights[2] = float(found - selected.begin() + 1);
      }
      frame.probeVisibility = probeVisibility->record(command, publishedBake, selected);
      if (!frame.probeVisibility)
        for (auto &light : lights) light.responseWeights[2] = 0;
    }
    prepareDepthBatch(publishedBake, draws);
    step(cpu.lighting);
    frame.reflectionProbes = reflections || techniquePlan.inlineReflections || waterPass || !frame.viewModelCommands.empty()
        ? reflectionDescriptor() : probes::Descriptors{};
    prepareReflectionMasks(waterMaterials);
    if (clusterBuildLights != 0)
      data.clusterInfo[0] = clusterListCapacity(runtimeLights, data.grid[3],
          maxStorageBufferRange, options.clusterLights);
    statistics.clusterLightCapacity = data.clusterInfo[0];
    // Empty frames need a valid descriptor only. Keep any existing allocation
    // for later frames, and let ensure() provide the minimum on first use.
    const bool defaultConeMasks = mixed::bakedLightMasksEnabled() && data.clusterInfo[2] != 0u;
    // Vulkan guarantees at least 65535 compute groups in X. Each group
    // handles 64 chart rows in addition to its ordinary cluster work.
    constexpr uint32_t chartDispatchLimit = 65535u * 64u;
    const bool chartConeMasks = defaultConeMasks && data.occlusion[1] != 0u &&
        data.occlusion[1] <= chartDispatchLimit && !std::getenv("REMIX_DEBUG_DISABLE_CLUSTER_CHART_CONES");
    const bool coneMasks = bakedReceivers && runtimeLights != 0 && runtimeLights <= 32 &&
        VkDeviceSize(data.grid[3]) * (data.clusterInfo[0] + clusterHeaderWords + 1 + uint32_t(chartConeMasks)) * sizeof(uint32_t) +
            (chartConeMasks ? VkDeviceSize(data.occlusion[1]) * sizeof(uint32_t) : 0) <=
            maxStorageBufferRange &&
        (defaultConeMasks || std::getenv("REMIX_DEBUG_CLUSTER_CONE_MASKS"));
    if (coneMasks) {
      data.clusterInfo[3] |= clusterConeMaskFlag;
      if (defaultConeMasks || std::getenv("REMIX_DEBUG_CLUSTER_CONE_INTERVALS"))
        data.clusterInfo[3] |= clusterConeIntervalFlag;
      if (defaultConeMasks || std::getenv("REMIX_DEBUG_CLUSTER_CONE_PLANES"))
        data.clusterInfo[3] |= clusterConePlaneFlag;
      if (chartConeMasks) data.clusterInfo[3] |= clusterChartConeFlag;
      else if (std::getenv("REMIX_DEBUG_CLUSTER_MOVING_CONES"))
        data.clusterInfo[3] |= clusterMovingConeFlag;
    }
    const VkDeviceSize clusterWords = VkDeviceSize(data.grid[3]) *
        (data.clusterInfo[0] + clusterHeaderWords + uint32_t(coneMasks) + uint32_t(coneMasks && chartConeMasks));
    const VkDeviceSize clusterBytes = clusterBuildLights == 0 ? 0 : clusterWords * sizeof(uint32_t);
    for (const auto bytes : {clusterBytes, VkDeviceSize(lights.size() * sizeof(LightData)),
                             VkDeviceSize(draws.size() * sizeof(DrawData))})
      if (bytes > maxStorageBufferRange)
        throw VK_ERROR_TOO_MANY_OBJECTS;
    ensure(frame.constants, sizeof(data), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    ensure(frame.lights, lights.size() * sizeof(LightData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    const auto drawBytes = draws.size() * sizeof(DrawData);
    if (!frame.draws || frame.draws->capacity < drawBytes) frame.uploadedDraws.clear();
    ensure(frame.draws, drawBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    // Only compute writes and fragment shading reads this list. Keeping it
    // GPU-local avoids scattered writes into host-visible memory on discrete GPUs.
    const VkBufferUsageFlags clusterUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        (chartHighlightSupport ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0);
    auto ensureClusters = [&](VkDeviceSize bytes) {
      if (!frame.clusters || frame.clusters->capacity < bytes)
        frame.chartHighlightOffset = VK_WHOLE_SIZE;
      ensure(frame.clusters, bytes, clusterUsage, Buffer::Memory::Device);
    };
    const VkDeviceSize chartConeBytes = (data.clusterInfo[3] & clusterChartConeFlag)
        ? VkDeviceSize(data.occlusion[1]) * sizeof(uint32_t) : 0;
    const VkDeviceSize clusterStorageBytes = clusterBytes + chartConeBytes;
    const auto highlightBytes = chartHighlights.words ? chartHighlights.words->size() * sizeof(uint32_t) : 0;
    bool useHighlights = clusterBuildLights != 0 && highlightBytes &&
        clusterStorageBytes + highlightBytes <= maxStorageBufferRange;
    if (useHighlights) {
      try {
        ensureClusters(clusterStorageBytes + highlightBytes);
        recordChartHighlights(command, frame, clusterStorageBytes, chartHighlights.words);
      } catch (VkResult error) {
        if (error != VK_ERROR_OUT_OF_HOST_MEMORY && error != VK_ERROR_OUT_OF_DEVICE_MEMORY) throw;
        useHighlights = false;
      }
    }
    if (useHighlights) {
      data.occlusion[2] = uint32_t(clusterStorageBytes / sizeof(uint32_t)) | chartHighlights.flags;
    } else {
      // A small runtime prefix can still use a membership header while a
      // chart table is absent. The complete fallback list remains available.
      if (bakedReceivers && runtimeLights != 0 && runtimeLights <= 32)
        data.occlusion[2] = mixed::ChartHighlightField::clusterMembershipFlag;
      // The compute pass writes only the cluster prefix. A temporary fallback
      // can keep the cached mask when that prefix does not overlap it.
      if (clusterStorageBytes > frame.chartHighlightOffset)
        frame.chartHighlightOffset = VK_WHOLE_SIZE;
      ensureClusters(clusterStorageBytes);
    }
    if (useHighlights != chartHighlightsActive) {
      chartHighlightsActive = useHighlights;
      if (useHighlights)
        std::fprintf(stderr, "Forward %s active (%zu bytes)\n",
                     (chartHighlights.flags & mixed::ChartHighlightField::exactVisibilityFlag)
                         ? "exact chart visibility masks" : "automatic chart highlight shortlist",
                     size_t(highlightBytes));
      else
        std::fprintf(stderr, "Forward chart highlights: using full light lists\n");
    }
    frame.lights->write(lights.data(), lights.size() * sizeof(LightData));
    const auto uploadStarted = std::chrono::steady_clock::now();
    if (uploadStamps.empty()) {
      frame.uploadedDraws.clear();
      frame.draws->write(draws.data(), drawBytes);
      cpu.drawUploadBytes = drawBytes;
      cpu.drawUploadRanges = drawBytes != 0;
    } else {
      // This is the only word patched after the reusable base record is
      // prepared: receiver direct-light selection and the reflection layer.
      for (size_t i = 0; i < uploadStamps.size(); ++i)
        uploadStamps[i].materialFlags = draws[i].maps[0];
      try {
        forEachDrawUpload(draws.size(), uploadStamps, frame.uploadedDraws, [&](size_t first, size_t count) {
          const size_t bytes = count * sizeof(DrawData);
          frame.draws->copyToMapped(draws.data() + first, bytes, first * sizeof(DrawData));
          cpu.drawUploadBytes += bytes;
          ++cpu.drawUploadRanges;
        });
        if (cpu.drawUploadBytes) frame.draws->flush();
        frame.uploadedDraws.assign(uploadStamps.begin(), uploadStamps.end());
      } catch (...) {
        // A partial copy must not be reused after an aborted upload.
        frame.uploadedDraws.clear();
        throw;
      }
    }
    cpu.drawUploadMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - uploadStarted).count();
    probes::dumpFrameData(".draws.bin", draws.data(), draws.size() * sizeof(DrawData));
    probes::dumpFrameData(".lights.bin", lights.data(), lights.size() * sizeof(LightData));
    const uint32_t capacity = uint32_t(frame.commands.size() + frame.staticCommands.size() +
                                      frame.terrainCommands.size() + frame.waterCommands.size() +
                                      frame.viewModelCommands.size() + frame.viewModelCasters.size()) + 3;
    if (!frame.pool || frame.poolCapacity < capacity) {
      if (frame.pool)
        vkDestroyDescriptorPool(device, frame.pool, nullptr);
      frame.pool = VK_NULL_HANDLE;
      frame.poolCapacity = std::max(64u, capacity);
      const VkDescriptorPoolSize sizes[] = {
          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 7},
          {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 18},
          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, frame.poolCapacity * materialTextureCount + 23}};
      const VkDescriptorPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                            .maxSets = frame.poolCapacity,
                                            .poolSizeCount = 3,
                                            .pPoolSizes = sizes};
      check(vkCreateDescriptorPool(device, &info, nullptr, &frame.pool));
    }
    frame.scene = allocate(frame, sceneLayout);
    frame.composite = allocate(frame, compositeSetLayout);
    prepareSky(command, resources);
    if (waterPass) {
      water::Parameters parameters;
      parameters.projection = scene::inverse(data.inverseProjection);
      parameters.inverseCamera = inverseCamera;
      parameters.cameraMedium = resources.cameraMedium();
      frame.waterMedium = parameters.cameraMedium[3] > 0;
      parameters.target = {float(extent.width), float(extent.height), options.waterDistance / options.sceneScale,
                            .002f / options.sceneScale};
      parameters.settings = {options.waterThickness / options.sceneScale,
                              parameters.cameraMedium[3] > 0 ? 1.f : 0.f, options.sceneScale, 0};
      const auto up = transformVector(resources.dome().worldToLocal, {0, 0, 1});
      std::copy(up.begin(), up.end(), parameters.domeUp.begin());
      const float light = sun.isDistant ? std::max(-direction[2], 0.f) / 3.14159265359f : 0;
      for (uint32_t c = 0; c < 3; ++c) parameters.sunFog[c] = sun.radiance[c] * light;
      const auto screen = reflections ? reflections->screenInputs() : Reflections::ScreenInputs{};
      parameters.reflectionTrace = {options.ssrDistance / options.sceneScale,
          options.ssrThickness / options.sceneScale, options.reflectionSampleBias(), options.ssrRoughness};
      parameters.reflectionConfig = {uint32_t(samples), options.ssrScale,
          screen.depth.imageView ? options.ssrSteps : 0u,
          uint32_t(std::bit_width(std::max(extent.width, extent.height)))};
      waterPass->prepare(slot, parameters, waterMaterials,
                          {frame.reflectionProbes, frame.skyConstants->descriptor(), frame.skyImage,
                           screen.depth, screen.normals, screen.color});
      const auto medium = waterPass->parameters(slot);
      const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = frame.composite, .dstBinding = 5, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &medium};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    const VkDescriptorBufferInfo buffers[] = {frame.constants->descriptor(), frame.lights->descriptor(),
                                              frame.clusters->descriptor(), frame.draws->descriptor()};
    VkWriteDescriptorSet writes[14]{};
    for (uint32_t i = 0; i < 4; ++i)
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                   .dstSet = frame.scene,
                   .dstBinding = i,
                   .descriptorCount = 1,
                   .descriptorType =
                       i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                   .pBufferInfo = &buffers[i]};
    const VkDescriptorImageInfo images[] = {
        {sampler, sunMaps->view(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        {sampler, resolved ? resolved->view : color->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {sampler, depth->view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        reflections ? reflections->output()
                    : VkDescriptorImageInfo{sampler, resolved ? resolved->view : color->view,
                                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    for (uint32_t i = 0; i < 4; ++i)
      writes[4 + i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       .dstSet = i == 0 ? frame.scene : frame.composite,
                       .dstBinding = i == 0 ? 4u : i - 1,
                       .descriptorCount = 1,
                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       .pImageInfo = &images[i]};
    vkUpdateDescriptorSets(device, 8, writes, 0, nullptr);
    const VkDescriptorImageInfo viewModelImage{sampler,
        frame.viewModelCommands.empty() ? images[1].imageView : viewModelTarget->color(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet viewModelWrite{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.composite, .dstBinding = 6, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &viewModelImage};
    vkUpdateDescriptorSets(device, 1, &viewModelWrite, 0, nullptr);
    // All-off weights select the base field while keeping the last matching
    // bake's completed composition available for a repeated switch.
    const bool composeStyles = techniquePlan.bakedDiffuse() || techniquePlan.composesBakedDirect();
    const auto compositionSource = composeStyles ? publishedBake : nullptr;
    frame.styledLighting = styledLighting ? styledLighting->record(command, compositionSource, data.styleScales,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch).count(),
        statistics.activeStyledGroups == 0) : nullptr;
    const auto irradiance = frame.styledLighting
        ? frame.styledLighting->probes() : baking->descriptor();
    writes[8] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 .dstSet = frame.scene,
                 .dstBinding = 5,
                 .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                 .pBufferInfo = &irradiance};
    vkUpdateDescriptorSets(device, 1, &writes[8], 0, nullptr);
    frame.constants->write(&data, sizeof(data));
    probes::dumpFrameData(".world-frame.bin", &data, sizeof(data));
    auto surfaceAtlas = frame.styledLighting
        ? frame.styledLighting->surfaces() : baking->surfaceDescriptor();
    surfaceAtlas.sampler = surfaceSampler;
    writes[9] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                 .dstSet = frame.scene,
                 .dstBinding = 6,
                 .descriptorCount = 1,
                 .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 .pImageInfo = &surfaceAtlas};
    vkUpdateDescriptorSets(device, 1, &writes[9], 0, nullptr);
    const VkDescriptorImageInfo localImages[] = {
        {sampler, localMaps->staticView(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        {sampler, localMaps->dynamicView(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}};
    for (uint32_t i = 0; i < 2; ++i)
      writes[10 + i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                        .dstSet = frame.scene,
                        .dstBinding = 7 + i,
                        .descriptorCount = 1,
                        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        .pImageInfo = &localImages[i]};
    vkUpdateDescriptorSets(device, 2, &writes[10], 0, nullptr);
    // The world shader does not read this binding. Keep it valid so an overlay
    // descriptor copy can replace it with the isolated self-shadow array.
    const VkWriteDescriptorSet selfShadowDefault{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.scene, .dstBinding = 11, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &localImages[1]};
    vkUpdateDescriptorSets(device, 1, &selfShadowDefault, 0, nullptr);
    auto occlusion = baking->occlusionDescriptor();
    occlusion.sampler = sampler;
    writes[12] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = frame.scene,
                  .dstBinding = 9,
                  .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  .pImageInfo = &occlusion};
    vkUpdateDescriptorSets(device, 1, &writes[12], 0, nullptr);
    auto visibilityPages = baking->visibilityDescriptor();
    visibilityPages.sampler = sampler;
    writes[13] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = frame.scene,
                  .dstBinding = 10,
                  .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                  .pImageInfo = &visibilityPages};
    vkUpdateDescriptorSets(device, 1, &writes[13], 0, nullptr);
    const VkDescriptorBufferInfo sunDepthBuffers[]{baking->sunDepthTable(), baking->sunDepthValues()};
    VkWriteDescriptorSet sunDepthWrites[2];
    for (uint32_t i = 0; i < 2; ++i)
      sunDepthWrites[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.scene,
          .dstBinding = 20 + i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = &sunDepthBuffers[i]};
    vkUpdateDescriptorSets(device, 2, sunDepthWrites, 0, nullptr);
    // A declined optional field keeps every selected slot zero. Bind a valid
    // existing buffer as fallback; the shader never addresses it in that case.
    const auto probeField = frame.probeVisibility ? frame.probeVisibility->descriptor() : irradiance;
    const VkWriteDescriptorSet probeWrite{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = frame.scene, .dstBinding = 22, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &probeField};
    vkUpdateDescriptorSets(device, 1, &probeWrite, 0, nullptr);
    prepareViewModelDescriptors();
    step(cpu.uploads);
    prepareMaterialDescriptors(command, resources, frame);
    step(cpu.materials);
    statistics.draws = uint32_t(frame.commands.size() + frame.terrainCommands.size() +
                                frame.waterCommands.size() + frame.viewModelCommands.size());
    statistics.shadowedLights = activeSlotCount;
    statistics.emptyMovingShadowMaps =
        uint32_t(std::count(emptyMovingShadows.begin(), emptyMovingShadows.end(), true));
    statistics.shadowOverflow = shadowSelection.overflow;
    statistics.staticShadowUpdates =
        uint32_t(std::count(shadowSelection.dirty.begin(), shadowSelection.dirty.end(), true));
    statistics.staticSunUpdates = uint32_t(std::count(frame.staticSunDirty.begin(), frame.staticSunDirty.end(), true));
    statistics.capturedCasters = capturedCasters;
    statistics.liveCasters = uint32_t(frame.commands.size()) - statistics.capturedCasters;
    statistics.staticCasterPreparations = uint32_t(frame.staticCommands.size());
    probes::dumpFrameData(".shadow-preparation.bin", &statistics.staticCasterPreparations,
                          sizeof(statistics.staticCasterPreparations));
    const uint32_t shadowPolicy[] = {
        statistics.capturedCasters, statistics.liveCasters, statistics.staticSunUpdates,
        statistics.staticShadowUpdates,
        uint32_t(std::count_if(frame.commands.begin(), frame.commands.end(), [](const auto &draw) {
          return !draw.captured && draw.source.classification == REMIXAPI_INSTANCE_STATIC_EXT;
        }))};
    probes::dumpFrameData(".shadow-policy.bin", shadowPolicy, sizeof(shadowPolicy));
    statistics.lights = uint32_t(lights.size());
    statistics.clusteredLights = runtimeLights;
    statistics.clusterBuildLights = clusterBuildLights;
    statistics.fullyBakedLights = uint32_t(lights.size()) - runtimeLights;
    statistics.clusters = data.grid[3];
    statistics.geometryBytes = spareGeometryBytes;
    statistics.spareGeometryBytes = spareGeometryBytes;
    for (const auto &[key, value] : geometries)
      statistics.geometryBytes += value->vertices->allocationBytes + value->indices->allocationBytes;
    statistics.bufferBytes = statistics.geometryBytes;
    if (waterPass) statistics.bufferBytes += waterPass->bufferBytes();
    if (reflections)
      statistics.bufferBytes += reflections->bufferBytes();
    std::array<const Buffer *, gpuFrameCount> depthPositions{};
    size_t depthPositionCount = 0;
    std::array<const opaque_batch::Arena *, gpuFrameCount * 2> opaqueArenas{};
    size_t opaqueArenaCount = 0;
    for (const auto &submitted : frames) {
      for (const auto &arena : submitted.residentOpaque) {
        const auto end = opaqueArenas.begin() + opaqueArenaCount;
        if (arena && std::find(opaqueArenas.begin(), end, arena.get()) == end) {
          opaqueArenas[opaqueArenaCount++] = arena.get();
          statistics.bufferBytes += arena->bytes();
        }
      }
      if (submitted.depthBatch) {
        statistics.bufferBytes += submitted.depthBatch->bytes();
        if (const auto *positions = submitted.depthBatch->residentPositions()) {
          const auto end = depthPositions.begin() + depthPositionCount;
          if (std::find(depthPositions.begin(), end, positions) == end)
            depthPositions[depthPositionCount++] = positions;
          else
            statistics.bufferBytes -= submitted.depthBatch->residentBytes();
        }
      }
      for (const auto *buffer : {submitted.constants.get(), submitted.lights.get(), submitted.draws.get(),
                                 submitted.clusters.get(), submitted.skyConstants.get(),
                                 submitted.chartHighlightUpload.get(),
                                 submitted.viewModelConstants.get(), submitted.viewModelReflectionConstants.get()})
        if (buffer)
          statistics.bufferBytes += buffer->allocationBytes;
      for (const auto &geometry : submitted.posedGeometry)
        for (const auto *buffer : {geometry->vertices.get(), geometry->indices.get()})
          if (buffer) statistics.bufferBytes += buffer->allocationBytes;
    }
    step(cpu.publication);
    statistics.cpuRecording.preparation = cpu;
  }
} // namespace remix::forward
