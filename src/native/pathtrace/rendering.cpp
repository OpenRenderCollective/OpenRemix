#include "pathtrace/gpu.h"
#if REMIX_HAS_NUMOS
#include "sky/renderer.h"
#endif
#include "pathtrace/sharc_policy.h"
#include "scene/emission.h"
#include <functional>
#include <algorithm>
#include <array>
#include "upscale/ngx.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>

namespace remix {
  using namespace scene;
  using namespace trace::detail;

  namespace {
    // The exposed radiance that the SDR composite (postfx composite.glsl's
    // contrast, then pathtrace/shaders/display.glsl) shows as `shown`: its
    // gamma, the prism tone map and the contrast undone. The tone map nears
    // 1 only asymptotically, so a channel shows at most .99 (252 of 255).
    std::array<float, 3> displayedRadiance(const float shown[3], bool prism, bool bt709, float contrast) {
      std::array<float, 3> linear;
      for (int k = 0; k < 3; ++k)
        linear[k] = std::pow(std::clamp(shown[k], 0.f, .99f), 2.2f);
      if (prism) {
        // display.glsl: outset * reinhardPiecewiseSmooth(inset * c, 1, .18),
        // outset being inset's inverse (both column-major there); in BT.709,
        // the curve alone.
        static constexpr float inset[3][3] = {{.72634649f, .16665483f, .10699868f},
                                              {.13423698f, .70013888f, .16562414f},
                                              {.07263955f, .06012051f, .86723994f}};
        static constexpr float outset[3][3] = {{1.45021560f, -.33533138f, -.11488422f},
                                               {-.25347057f, 1.51071102f, -.25724045f},
                                               {-.10389769f, -.07664130f, 1.18053899f}};
        auto apply = [](const float (&m)[3][3], const std::array<float, 3> &v) {
          return std::array<float, 3>{m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
                                      m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
                                      m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
        };
        constexpr float anchor = .18f, range = 1 - anchor;
        auto curve = [&](float t) { return anchor + range * t / (1 + t * std::exp(-.01f / (t * t))); };
        auto tone = bt709 ? linear : apply(inset, linear);
        for (float &y : tone) {
          if (y <= anchor)
            continue;
          float lo = 0, hi = 1e4f; // t = (x - anchor) / range: the curve rises with it
          for (int i = 0; i < 60; ++i) {
            const float mid = .5f * (lo + hi);
            (curve(mid) < y ? lo : hi) = mid;
          }
          y = anchor + range * hi;
        }
        linear = bt709 ? tone : apply(outset, tone);
      }
      for (float &c : linear) {
        c = std::max(c, 0.f);
        if (contrast > 0) // composite.glsl: c = (c / .18)^contrast * .18
          c = .18f * std::pow(c / .18f, 1 / contrast);
      }
      return linear;
    }
  } // namespace

  void PathTracer::Gpu::prepare(VkCommandBuffer command, RasterRenderer &resources,
                                const TraceOptions &requestedOptions, scene::TraceFrame &prepared) {
    // FrameBreakdownEXT phases: each lap charges the time since the previous one.
    auto lapStart = std::chrono::steady_clock::now();
    auto lap = [&](double &phase) {
      const auto now = std::chrono::steady_clock::now();
      phase += std::chrono::duration<double, std::milli>(now - lapStart).count();
      lapStart = now;
    };
    struct FinalLap {
      decltype(lap) &charge;
      double &phase;
      ~FinalLap() { charge(phase); }
    } finalLap{lap, breakdown.passesMilliseconds};
    const auto options = effectiveOptions(requestedOptions);
    // rtx.native.pathtrace.hardwareFaceCulling as this frame's partitions were
    // proved with it (prepareScene): BLAS opacity, instance flags and ray flags
    // must agree.
    const bool faceCulling = opacityCache.oneSidedOpaqueEnabled();
    debugView = options.debugView;
    const bool falseColor = debugView != 0 && debugView != 6 && debugView != 7;
    // The false colour debug views are shown without the tone curve.
    falseColorView = falseColor;
    if (timestamps) {
      vkCmdResetQueryPool(command, timestamps, 0, 12);
      vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestamps, 0);
    }
    complete(command);
    configureProfile(options);
    if (options.localDirectClamp != previousDirectClamp || options.indirectClamp != previousIndirectClamp ||
        options.localFireflyFilter != previousFireflyFilter || options.relativeClamps != previousRelativeClamps) {
      history.clear();
      stats.accumulationCount = 0;
      previousDirectClamp = options.localDirectClamp;
      previousIndirectClamp = options.indirectClamp;
      previousFireflyFilter = options.localFireflyFilter;
      previousRelativeClamps = options.relativeClamps;
    }
    rendered = false;
    pendingTime = std::chrono::steady_clock::now();
    rouletteActive = options.russianRoulette && options.rouletteMinBounces < options.bounces && !rouletteFailed;
    const uint64_t integrator = options.samples | uint64_t(options.bounces) << 8 | uint64_t(options.accumulate) << 16 |
                                uint64_t(bool(denoiser) && postReblur) << 17 |
                                uint64_t(bool(denoiser) && postTaa) << 18 | uint64_t(options.rasterPrimary) << 19 |
                                uint64_t(bool(sharc.stats.active)) << 20 | uint64_t(options.sharcDebug) << 21 |
                                uint64_t(options.pbrLocalReuse) << 22 | uint64_t(options.russianRoulette) << 23 |
                                uint64_t(options.rouletteMinBounces) << 24 | uint64_t(rouletteFailed) << 27;
    history.begin(resources.temporalEpoch(), integrator, extent.width, extent.height);
    pendingVertices.clear();
    pendingVertices.reserve(previousVertices.size());
    const auto emissionMode = options.freezeEmissiveRadiance ? 2u : options.stabilizeEmissiveLighting ? 1u : 0u;
    std::vector<VkDescriptorImageInfo> textures;
    // The slots of textures holding sRGB-encoded texels (frame.srgbTextures).
    std::vector<uint32_t> srgbSlots;
    // The scene signature: sky draws first, the tables' segments, then the
    // frame's lighting and settings (append writes to the current segment).
    trace::SceneSignature signature;
    std::vector<uint8_t> *sceneBytes = &signature.head;
    auto append = [&](const void *data, size_t size) {
      const auto *bytes = static_cast<const uint8_t *>(data);
      sceneBytes->insert(sceneBytes->end(), bytes, bytes + size);
    };
    for (const auto &draw : resources.draws())
      if (draw.camera == REMIXAPI_CAMERA_TYPE_SKY) {
        append(draw.model.data(), sizeof(draw.model));
        const auto material = scene::TemporalHistory::materialSignature(draw);
        append(&material, sizeof(material));
        append(draw.surface->vertices.data(), draw.surface->vertices.size() * sizeof(scene::Vertex));
        append(draw.surface->indices.data(), draw.surface->indices.size() * sizeof(uint32_t));
        const auto &camera = resources.camera(REMIXAPI_CAMERA_TYPE_SKY);
        append(camera.data(), sizeof(camera));
        if (draw.material->fps) {
          auto animationFrame = uint64_t(prepared.seconds * draw.material->fps);
          append(&animationFrame, sizeof(animationFrame));
        }
        append(draw.texcoord.data(), sizeof(draw.texcoord));
        if (draw.scrolling())
          append(&prepared.seconds, sizeof(prepared.seconds));
      }
    sceneBytes = &signature.frame;
    // Dynamic textures (remixapi_UpdateTextureEXT) keep their fingerprint:
    // what their images show is part of the scene through this count.
    {
      const uint64_t dynamicTextures = resources.dynamicTextureGeneration();
      append(&dynamicTextures, sizeof(dynamicTextures));
    }
    // Units of a static set that is not traced any more: once no committed
    // frame needs their history, let them go.
    if (!prepared.staticUnits && !resources.persistentStatic() && !statics.units().empty() &&
        statics.committedAbsent()) {
      tables.reset();
      statics.clear();
    }
    lap(breakdown.traceSetupMilliseconds);
    if (!workers)
      workers = std::make_unique<WorkerPool>();
    // The frame's tables: surface table, primary draws, TLAS inputs, SHARC
    // and signature bytes, texture descriptors and temporal staging. With
    // the persistent static set, its units' parts are kept across frames and
    // only changed units are built again (frame_tables.h).
    history.setFallback(&statics);
    water.wanted = prepared.water;
    blood.wanted = prepared.blood;
    prepareBlood(command);
    // Geometry and texture uploads are recorded while the tables are built.
    gpu::GpuScope uploadTime(command, "Scene uploads (geometry, textures)");
    assembleJobs.clear(); // Only this command buffer's copies feed its jobs.
    configureShells(options);
    TableViews views{this, command};
    const trace::FrameTables<TableViews>::Inputs tableInputs{prepared,        &statics,
                                                             history,         previousVertices,
                                                             pendingVertices, *workers,
                                                             ++prepareSerial, options.pbrLocalReuse,
                                                             digestEnabled,   PathTracer::textureLimit,
                                                             &materialTicks,  &temporalTicks,
                                                             rrActive()};
    tables.build(views, tableInputs);
    publishShells();
    {
      const auto &s = tables.statistics();
      auto &out = staticStatistics;
      out.active = prepared.staticUnits;
      out.units = s.staticUnits;
      out.surfaces = tables.prefixSurfaces();
      out.reusedSurfaces = s.staticReused;
      out.rebuiltSurfaces = s.staticRebuilt;
      out.dynamicSurfaces = s.dynamicSurfaces;
      out.rebuiltUnits = s.rebuiltUnits;
      out.temporalSurfaces = s.temporalSurfaces;
      out.relayouts = s.relayouts;
      out.tableMilliseconds = s.staticMilliseconds;
      if (staticValidation && prepared.staticUnits) {
        ++out.validations;
        const auto mismatch = tables.validate(views, tableInputs);
        if (!mismatch.empty()) {
          ++out.mismatches;
          std::snprintf(out.mismatch, sizeof(out.mismatch), "%s", mismatch.c_str());
          if (!staticMismatchLogged) {
            staticMismatchLogged = true;
            std::fprintf(stderr, "Persistent static set: kept tables differ from a rebuild: %s\n", mismatch.c_str());
          }
        }
      }
    }
    const auto flags = tables.flags();
    uint64_t reuseSignature = tables.reuseSignature();
    const bool hasCacheReceivers =
        flags.receivers || (options.sharcGlossySurfaces && flags.sharpReceivers) ||
        (options.sharcDynamicSurfaces &&
         (flags.dynamicReceivers || (options.sharcGlossySurfaces && flags.dynamicSharpReceivers)));
    const bool hasBlendedGeometry = flags.blended;
    decalMaterialsActive = flags.decal;
    subsurfaceActive = flags.subsurface && options.subsurface;
    const bool displacementActive = flags.displacement && options.displacement.on();
    // Without paint or subsurface scattering in the scene, the lighting
    // stages compile those out (selectLightingPipeline): prewarmed on a change.
    // With software ray queries the full stages stay: a lean variant compiles
    // for as long as the full one there (minutes) and traces no faster.
    if (const uint32_t lean = software ? 0u
                                       : (decalMaterialsActive ? 0u : uint32_t(variantNoPaint)) |
                                             (subsurfaceActive ? 0u : uint32_t(variantNoSubsurface)) |
                                             (displacementActive ? 0u : uint32_t(variantNoDisplacement));
        lean != leanLighting) {
      leanLighting = lean;
      prewarmPending = true;
      if (std::getenv("REMIX_LEAN_DIAGNOSTICS"))
        std::fprintf(stderr, "Lighting variants: paint %s, subsurface %s, displacement %s\n",
                     decalMaterialsActive ? "on" : "off", subsurfaceActive ? "on" : "off",
                     displacementActive ? "on" : "off");
    }
    shadowEarlyOutActive = options.shadowEarlyOut;
    // Texture descriptors in first-use order: the static prefix's (resolved
    // again only when the prefix changes) and the frame's other materials.
    {
      ScopedTicks time{materialTicks};
      auto sampled = [&](const trace::DescriptorRequest &request) {
        switch (request.kind) {
        case trace::DescriptorRequest::Albedo:
          return resources.sampledMaterial(request.material, command);
        case trace::DescriptorRequest::Map:
          return resources.sampledTexture(request.material, *request.texture, command);
        default:
          return resources.sampledEmission(request.material, command);
        }
      };
      // After sampled(request) created its image.
      auto srgb = [&](const trace::DescriptorRequest &request) {
        const auto &material = *request.material;
        return resources.textureSrgb(request.kind == trace::DescriptorRequest::Albedo ? material.texture.get()
                                     : request.kind == trace::DescriptorRequest::Map  ? request.texture->get()
                                                                                      : material.emissionTexture.get());
      };
      textures.reserve(tables.requestCount() + 1);
      if (const auto *prefix = tables.prefix()) {
        if (prefixTexturesGeneration != prefix->generation) {
          prefixTextures.clear();
          prefixSrgbSlots.clear();
          for (const auto &request : prefix->requests) {
            prefixTextures.push_back(sampled(request));
            if (srgb(request))
              prefixSrgbSlots.push_back(uint32_t(prefixTextures.size() - 1));
          }
          prefixTexturesGeneration = prefix->generation;
        }
        textures = prefixTextures;
        srgbSlots = prefixSrgbSlots;
      }
      for (const auto &request : tables.tail().requests) {
        textures.push_back(sampled(request));
        if (srgb(request))
          srgbSlots.push_back(uint32_t(textures.size() - 1));
      }
    }
    uploadTime.close();
    breakdown.traceInstances += tables.instanceCount();
    lap(breakdown.traceSurfacesMilliseconds);
    breakdown.traceSurfaces += tables.surfaceCount();
    breakdown.primaryDraws += tables.primaryCount();
    // Retire absent deformation instances after their last-use fence. Rigid
    // geometry remains cached for the lifetime of its shared CPU mesh.
    // A view's owner can only have expired if a CPU mesh was released since
    // the last full scan; unused skins retire every frame.
    auto retire = [&](decltype(meshes)::iterator it) {
      retiredGeometry.push_back(std::move(it->second.geometry));
      for (auto &vertices : it->second.vertices)
        retiredBuffers.push_back(std::move(vertices));
      deformViews.erase(&it->first);
      return meshes.erase(it);
    };
    const uint64_t releases = scene::meshReleases.load(std::memory_order_acquire);
    if (releases != meshReleasesSeen) {
      meshReleasesSeen = releases;
      for (auto it = meshes.begin(); it != meshes.end();) {
        if (it->second.owner.expired() || (std::get<1>(it->first) && it->second.lastUse != sequence))
          it = retire(it);
        else
          ++it;
      }
    } else if (!deformViews.empty()) {
      std::vector<const MeshViewKey *> unused;
      for (const auto *key : deformViews) {
        const auto found = meshes.find(*key);
        if (found != meshes.end() && (found->second.owner.expired() || found->second.lastUse != sequence))
          unused.push_back(key);
      }
      for (const auto *key : unused)
        retire(meshes.find(*key));
    }
    for (auto it = updateViews.begin(); it != updateViews.end();) {
      auto view = meshes.find(it->second);
      if (view == meshes.end() || view->second.updateStream.get() != std::get<0>(it->first))
        it = updateViews.erase(it);
      else
        ++it;
    }
    lap(breakdown.retireMilliseconds);
    {
      gpu::GpuScope scope(command, "Delta vertex assembly");
      recordAssemble(command);
    }
    // Geometry uploads (and delta-assembled shading vertices) feed both AS
    // construction and BDA reads in the compute shader.
    // (Software structures are uploads themselves: no build stage or access.)
    barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            (software ? 0u : buildStage) | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            (software ? 0u : asRead) | VK_ACCESS_SHADER_READ_BIT);
    {
      gpu::GpuScope scope(command, "BLAS builds, refits, compaction");
      buildBottom(command);
      // Compaction is also an AS write, including on a frame with no new BLAS work.
      if (!software)
        barrier(command, buildStage, asWrite, buildStage, asRead);
    }
    {
      gpu::GpuScope scope(command, "TLAS builds");
      buildTop(command, tables.staticInputs(), tables.dynamicInputs(), options.forceRebuild, tables.staticGeneration(),
               faceCulling, options.combinedTlas);
      if (software)
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      else
        barrier(command, buildStage, asWrite, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, asRead);
    }
    if (timestamps)
      vkCmdWriteTimestamp(
          command, software ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          timestamps, 1);
    lap(breakdown.traceAccelerationMilliseconds);
    trace::g_accelNow.total = trace::g_accelNow.bottom + trace::g_accelNow.top;
    if (trace::g_accelNow.total > trace::g_accelCosts.total)
      trace::g_accelCosts = trace::g_accelNow;
    profileAcceleration();
    trace::g_accelNow = {};
    // An empty frame uploads one default surface.
    const TraceSurface emptySurface{};
    const size_t prefixSurfaceCount = tables.prefixSurfaces(), tailSurfaceCount = tables.tail().surfaces.size();
    const bool noSurfaces = !prefixSurfaceCount && !tailSurfaceCount;
    const size_t surfaceCount = noSurfaces ? 1 : prefixSurfaceCount + tailSurfaceCount;
    const void *prefixData = prefixSurfaceCount ? tables.prefix()->surfaces.data() : nullptr;
    const void *tailData = noSurfaces ? &emptySurface : tables.tail().surfaces.data();
    const size_t prefixBytes = prefixSurfaceCount * sizeof(TraceSurface);
    const size_t tableBytes = surfaceCount * sizeof(TraceSurface);
    tables.signature(signature);
    const auto optical = tables.sheetMaterials();
    if (digestEnabled) {
      // Device addresses depend on allocation order; hash everything else.
      digest = tables.geometryDigest();
      if (!optical.empty())
        digest = hashBytes(optical.data(), optical.size() * sizeof(trace::SheetMaterial), digest);
      auto hashSurface = [&](const TraceSurface &surface) {
        auto copy = surface;
        const bool history = copy.previousVertices != 0;
        copy.vertices = copy.indices = copy.triangleMap = copy.traceIndices = 0;
        copy.previousVertices = history;
        digest = hashBytes(&copy, sizeof(copy), digest);
      };
      if (noSurfaces)
        hashSurface(emptySurface);
      for (size_t i = 0; i < prefixSurfaceCount + tailSurfaceCount; ++i)
        hashSurface(tables.surface(i));
      for (unsigned i = 0; i < 2; ++i)
        for (const auto &input : i ? tables.dynamicInputs() : tables.staticInputs()) {
          // boundsRevision counts rebuilds since startup: frame-count dependent.
          const uint64_t values[] = {i, input.id, input.sub, input.customIndex};
          digest = hashBytes(values, sizeof(values), digest);
          digest = hashBytes(input.model.data(), sizeof(input.model), digest);
          digest = hashBytes(&input.diagonal, sizeof(input.diagonal), digest);
        }
      for (size_t i = 0; i < tables.primaryCount(); ++i) {
        const auto &draw = tables.primary(i);
        const uint32_t values[] = {draw.surfaceIndex, draw.count, draw.blended};
        digest = hashBytes(draw.model.data(), sizeof(draw.model), digest);
        digest = hashBytes(values, sizeof(values), digest);
      }
    }
    lap(breakdown.signatureMilliseconds);
    gpu::GpuScope tableTime(command, "Surface table and light uploads");
    // A diagnostic placement switch replaces only this completed slot's table.
    if (table && table->host == deviceLocalScene) {
      table.reset();
      tableVersion = 0;
      tableShadow.clear();
    }
    using TableClock = std::chrono::steady_clock;
    const auto tableBegan = TableClock::now();
    const auto tableSince = [](TableClock::time_point t) {
      return std::chrono::duration<double, std::milli>(TableClock::now() - t).count();
    };
    trace::TableCosts tableCosts;
    tableCosts.bytes = tableBytes;
    // A table that no longer fits grows by half again, not to the size asked:
    // a scene gaining instances one at a time (props, ragdolls, NPCs spawned
    // in play) would otherwise replace both buffers of every slot at each
    // one. The old buffers go to the idle cache, not back to the driver.
    const size_t tableCapacity = (tableBytes + tableBytes / 2 + 65535) & ~size_t(65535);
    if (deviceLocalScene) {
      // Staged whole (a host write), copied to the device in the blocks that
      // differ from what this slot's table holds: a static world costs no
      // copy, and the kept static prefix is not even compared.
      if (!tableUpload || tableUpload->size < tableBytes) {
        tableUpload = buffer(tableCapacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, true);
        ++tableCosts.grown;
      }
      if (!table || table->size < tableBytes) {
        table =
            buffer(tableCapacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, true);
        tableShadow.clear(); // a new buffer holds nothing yet
        ++tableCosts.grown;
      }
      tableCosts.grow = tableSince(tableBegan);
      tableCosts.capacity = table->size;
      const size_t held = tableShadow.size();
      const bool kept = held >= prefixBytes && tableVersion && tableVersion == tables.prefixVersion();
      const size_t from = kept ? prefixBytes : 0;
      const auto writeBegan = TableClock::now();
      write(*tableUpload, {{prefixData, prefixBytes}, {tailData, tableBytes - prefixBytes}}, from);
      tableCosts.write = tableSince(writeBegan);
      const auto compareBegan = TableClock::now();
      if (tableShadow.size() < tableBytes)
        tableShadow.resize(tableBytes);
      std::vector<VkBufferCopy> regions;
      auto changed = [&](const void *data, size_t bytes, size_t base) {
        constexpr size_t block = 4096;
        const auto *source = static_cast<const uint8_t *>(data);
        for (size_t at = 0; at < bytes; at += block) {
          const size_t size = std::min(block, bytes - at), offset = base + at;
          if (offset + size <= held && !std::memcmp(tableShadow.data() + offset, source + at, size))
            continue;
          std::memcpy(tableShadow.data() + offset, source + at, size);
          if (!regions.empty() && regions.back().srcOffset + regions.back().size == offset)
            regions.back().size += size;
          else
            regions.push_back({.srcOffset = offset, .dstOffset = offset, .size = size});
        }
      };
      if (!kept)
        changed(prefixData, prefixBytes, 0);
      changed(tailData, tableBytes - prefixBytes, prefixBytes);
      if (regions.size() > 64) // scattered changes: one copy over their span
        regions = {{.srcOffset = regions.front().srcOffset,
                    .dstOffset = regions.front().srcOffset,
                    .size = regions.back().srcOffset + regions.back().size - regions.front().srcOffset}};
      if (!regions.empty())
        vkCmdCopyBuffer(command, tableUpload->handle, table->handle, uint32_t(regions.size()), regions.data());
      for (const auto &region : regions)
        tableCosts.copied += region.size;
      tableCosts.compare = tableSince(compareBegan);
      tableVersion = tables.prefixVersion();
    } else {
      // This slot's table may already hold the kept static prefix.
      bool kept = table && table->size >= tableBytes && tableVersion && tableVersion == tables.prefixVersion();
      if (!table || table->size < tableBytes) {
        // (Room to spare and part of a block, as hostBuffer's.)
        if (table)
          retiredBuffers.push_back(std::move(table));
        table = buffer(tableBytes + tableBytes / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, true);
        kept = false;
      }
      write(*table, {{prefixData, prefixBytes}, {tailData, tableBytes - prefixBytes}}, kept ? prefixBytes : 0);
      tableVersion = tables.prefixVersion();
    }
    tableCosts.total = tableSince(tableBegan);
    if (tableCosts.total > trace::g_tableCosts.total)
      trace::g_tableCosts = tableCosts;
    lap(breakdown.tableMilliseconds);
    // Emission constants, UVs and texture fingerprints already participate in
    // the scene signature above. Do not duplicate every triangle's reduction.
    auto &lighting = prepared.lighting;
    // Emissive sets select their own estimator (candidate count, solid-angle
    // sampling, split signals), and switching it resets the guiding history.
    // When the last emissive surface goes (the only glowing prop leaves the
    // host's view) the selection stays for a while, so a prop that returns
    // does not switch twice; the lights sampled are the frame's either way.
    if (lighting.hasEmissive)
      emissiveHold = 300;
    else if (!options.emissiveLights || !options.localLights)
      emissiveHold = 0;
    else if (emissiveHold)
      --emissiveHold;
    const bool hasEmissiveLights = lighting.hasEmissive || emissiveHold;
    emissionHistory = std::move(lighting.history);
    lightBvh = std::move(lighting.combined);
    lightVisibility = std::move(lighting.visibility);
    // The family trees come back whether or not this frame uses them: they
    // are the state the next update starts from (an unused tree is uploaded
    // when it is next used: its generation differs).
    if (lighting.families) {
      torchBvh = std::move(lighting.torch);
      emissiveBvh = std::move(lighting.emissive);
    }
    lighting.staged = false;
    emittingInstances = lighting.emittingInstances;
    dynamicEmittingInstances = lighting.dynamicEmittingInstances;
    lightUpdateMilliseconds = lighting.updateMilliseconds;
    if (++lightUpdatePeakFrames >= 300) {
      lightUpdatePeakFrames = 0;
      lightUpdatePeak[1] = std::exchange(lightUpdatePeak[0], 0.);
    }
    lightUpdatePeak[0] = std::max(lightUpdatePeak[0], lighting.updateMilliseconds);
    // Potentially visible light table and the partition it indexes: replaced
    // only when they change (rare), like the light tree's buffers.
    // They are shared by the frame slots: a replaced buffer stays until the
    // frames in flight that read it have completed.
    auto retireBuffer = [&](std::unique_ptr<Buffer> &out) {
      if (out)
        retiredBuffers.push_back(std::move(out));
    };
    if (!lightVisibility.table()) {
      retireBuffer(visibilityTable);
      retireBuffer(visibilityNodes);
      retireBuffer(visibilityLeaves);
      visibilityTableVersion = visibilityPartitionVersion = 0;
    } else {
      const auto &partition = *lightVisibility.partition();
      auto place = [&](std::unique_ptr<Buffer> &out, const void *data, size_t size) {
        if (deviceLocalScene) {
          retireBuffer(out);
          out = upload(command, data, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        } else {
          // As for the light tree (uploadLights): replace GPU-only allocations.
          if (out && !out->host)
            retireBuffer(out);
          hostBuffer(out, data, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        }
      };
      if (visibilityPartitionVersion != partition.version ||
          (visibilityNodes && visibilityNodes->host == deviceLocalScene)) {
        visibilityPartitionVersion = partition.version;
        place(visibilityNodes, partition.nodes.data(), partition.nodes.size() * sizeof(partition.nodes[0]));
        place(visibilityLeaves, partition.leafClusters.data(),
              std::max<size_t>(1, partition.leafClusters.size()) * sizeof(int32_t));
      }
      if (visibilityTableVersion != lightVisibility.version() ||
          (visibilityTable && visibilityTable->host == deviceLocalScene)) {
        visibilityTableVersion = lightVisibility.version();
        const auto &table = *lightVisibility.table();
        place(visibilityTable, table.data(), std::max<size_t>(1, table.size()) * sizeof(uint32_t));
        ++visibilityTableUploads;
      }
    }
    localAngularActive = hasEmissiveLights && options.emissiveSolidAngleSampling;
    // A denoiser built for split local lighting filters only the split pass's
    // signal: run that pass whenever it is, even with API (torch) lights only,
    // or their radiance reaches the image unfiltered through the opaque pass.
    splitLightingActive = options.separateLocalLighting != 0 &&
                          (postSplit || ((hasEmissiveLights || options.restir) && (!denoiser || rrActive())));
    auto uploadLights = [&](scene::LightBvh &bvh, uint64_t &uploadedGeneration, uint64_t &uploadedInstance,
                            std::unique_ptr<Buffer> &nodes, std::unique_ptr<Buffer> &emitters) {
      if ((!nodes || nodes->host == deviceLocalScene || uploadedGeneration != bvh.generation ||
           uploadedInstance != bvh.instance()) &&
          !bvh.nodes().empty()) {
        const size_t nodeBytes = bvh.nodes().size() * sizeof(scene::LightNode);
        const size_t emitterBytes = bvh.emitters().size() * sizeof(scene::LightEmitter);
        if (deviceLocalScene) {
          // This slot's own buffers, whose fence has completed: rewritten in
          // place while they are large enough. A new buffer per change (lights
          // that flicker or come and go change the set every frame, and its
          // size with it) allocated device memory on those frames, tens of ms
          // at times. Where the slot holds an earlier generation of the same
          // hierarchy, only what changed since is copied.
          const bool partial = nodes && emitters && !nodes->host && !emitters->host && nodes->size >= nodeBytes &&
                               emitters->size >= emitterBytes &&
                               bvh.changedSince(uploadedInstance, uploadedGeneration, changedEmitters, changedNodes);
          const auto place = [&](std::unique_ptr<Buffer> &out, const void *data, size_t size) {
            if (!out || out->host || out->size < size)
              out = buffer(size + size / 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           false, true);
            const VkBufferCopy copy = {.srcOffset = stage(data, size), .size = size};
            vkCmdCopyBuffer(command, staging.buffer->handle, out->handle, 1, &copy);
            trace::g_lightUploads.bytes += size;
            ++trace::g_lightUploads.regions;
          };
          const auto patch = [&](Buffer &out, const auto *data, const scene::LightBvh::Ranges &ranges) {
            if (ranges.empty())
              return;
            // Packed into one staging write (each stage() flushes).
            constexpr size_t stride = sizeof(*data);
            std::vector<VkBufferCopy> copies;
            copies.reserve(ranges.size());
            auto &packed = lightUploadPacking;
            packed.clear();
            for (const auto &[first, end] : ranges) {
              const size_t size = (end - first) * stride;
              copies.push_back({.srcOffset = packed.size(), .dstOffset = first * stride, .size = size});
              const auto *bytes = reinterpret_cast<const uint8_t *>(data + first);
              packed.insert(packed.end(), bytes, bytes + size);
            }
            const VkDeviceSize base = stage(packed.data(), packed.size());
            for (auto &copy : copies)
              copy.srcOffset += base;
            trace::g_lightUploads.bytes += packed.size();
            vkCmdCopyBuffer(command, staging.buffer->handle, out.handle, uint32_t(copies.size()), copies.data());
            trace::g_lightUploads.regions += copies.size();
          };
          ++(partial ? trace::g_lightUploads.partial : trace::g_lightUploads.whole);
          if (partial) {
            patch(*nodes, bvh.nodes().data(), changedNodes);
            patch(*emitters, bvh.emitters().data(), changedEmitters);
          } else {
            place(nodes, bvh.nodes().data(), nodeBytes);
            place(emitters, bvh.emitters().data(), emitterBytes);
          }
        } else {
          // This slot's fence has completed; replace GPU-only allocations before
          // hostBuffer tries to map them when a diagnostic switches back.
          if (nodes && !nodes->host)
            nodes.reset();
          if (emitters && !emitters->host)
            emitters.reset();
          hostBuffer(nodes, bvh.nodes().data(), nodeBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
          hostBuffer(emitters, bvh.emitters().data(), emitterBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        }
        uploadedGeneration = bvh.generation;
        uploadedInstance = bvh.instance();
      }
    };
    const bool splitFamilies = splitLightingActive && options.separateLocalLighting != 3;
    if (splitFamilies) {
      uploadLights(torchBvh, torchBufferGeneration, torchBufferInstance, torchNodes, torchEmitters);
      uploadLights(emissiveBvh, emissiveBufferGeneration, emissiveBufferInstance, emissiveNodes, emissiveEmitters);
    }
    uploadLights(lightBvh, lightBufferGeneration, lightBufferInstance, lightNodes, lightEmitters);
    if (deviceLocalScene)
      barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT);
    // remixapi_InstanceInfoWoundCutEXT: the wounded surfaces' vertices, from
    // their records in the table just written.
    const VkDeviceAddress woundAddress = evaluateWounds(command);
    tableTime.close();
    Frame frame = {};
    frame.woundVertices = woundAddress;
    frame.localConfig[0] = options.localLights && options.localIntensity > 0 ? lightBvh.active : 0;
    localIlluminationActive = frame.localConfig[0] != 0;
    // First-hit local shadow rays meet no layer to let light through:
    // without skipBlendedSecondaryRays, none in the scene; with it, none
    // outside the wholly blended instances those rays leave out.
    localFirstHitActive =
        localIlluminationActive && !(options.skipBlendedSecondaryRays ? flags.shadowBlended : hasBlendedGeometry);
    frame.splitLocal[0] = splitLightingActive ? options.separateLocalLighting : 0;
    frame.splitLocal[1] = localIlluminationActive && splitFamilies ? torchBvh.active : 0;
    frame.splitLocal[2] = localIlluminationActive && splitFamilies ? emissiveBvh.active : 0;
    {
      const float automatic = postProcessing && options.autoExposure ? postProcessing->statistics().exposure : 1.f;
      const float exposure = options.exposure * automatic;
      frame.displayLimits[0] = exposure > 0 && std::isfinite(exposure) ? options.emissiveDisplayLevel / exposure : 0.f;
    }
    frame.splitLocal[3] = debugView;
    frame.localConfig[1] = options.localSamples;
    frame.localConfig[2] = uint32_t(lightBvh.lightingGeneration);
    frame.localConfig[3] = uint32_t(lightBvh.lightingGeneration >> 32) |
                           (options.adaptiveLocalSampling ? 0x80000000u : 0u) |
                           (options.softSphereLights ? 0x20000000u : 0u) |
                           (hasEmissiveLights ? 0u : 0x40000000u); // sphere-only set: guide sphere lights too
    frame.localScale[0] = options.localIntensity;
    frame.localScale[1] = options.localRange;
    // Private, previously unused shader word: bounded candidate count. Keep
    // the established one-/many-sphere and <=4-emitter estimators unchanged.
    // rtx.native.pathtrace.emissiveCandidateBudget spreads a per-pixel
    // candidate count over the requested samples.
    const uint32_t emissiveCandidates =
        options.emissiveCandidateBudget
            ? std::clamp(options.emissiveCandidateBudget / std::max(options.localSamples, 1u), 1u,
                         options.emissiveCandidates)
            : options.emissiveCandidates;
    frame.localScale[2] = lightBvh.emitters().size() <= 4 ? 1.f
                          : hasEmissiveLights             ? float(emissiveCandidates)
                                                          : float(options.sphereCandidates);
    localResamplingActive = localIlluminationActive && frame.localScale[2] > 1;
    frame.localScale[3] = options.localRange > 0 ? 1.f / (options.localRange * options.localRange) : 0;
    frame.camera = resources.camera();
    primaryReverseDepth = resources.reverseDepth();
    // Camera rays: invert the view and the projection separately. The camera
    // matrix's clip z and w rows both carry the eye's translation and differ by
    // the near plane, which single precision loses far from the origin (most
    // with a near plane moved in for view models): ray origins would wander
    // and near geometry (the gun) jitter as the camera moves.
    frame.inverseCamera = scene::inverse(frame.camera);
    const auto eye = scene::inverse(resources.view());
    std::copy_n(eye.data() + 12, 3, frame.eye);
    upAxis.observe(eye);
    // Camera rays: the view and the projection inverted separately, without
    // the eye's translation (Frame::inverseCameraRelative).
    try {
      auto rotation = eye;
      rotation[12] = rotation[13] = rotation[14] = 0;
      frame.inverseCameraRelative = scene::multiply(rotation, scene::inverse(resources.projection()));
    } catch (...) {
      scene::Matrix toEye = scene::identity();
      for (int c = 0; c < 3; ++c)
        toEye[12 + c] = -frame.eye[c];
      frame.inverseCameraRelative = scene::multiply(toEye, frame.inverseCamera);
    }
    skyMaskCamera = frame.inverseCameraRelative;
    auto light = resources.light();
    // The NUMOS sky's sun and sky come from its previous frame: its work for
    // this one is recorded once the camera's jitter is known.
    skyApplied = false;
#if REMIX_HAS_NUMOS
    // A sky failure must not take the frame with it: the sky stays off until
    // its settings change.
    const auto guardSky = [&](auto &&work) {
      std::string error;
      try {
        work();
        return;
      } catch (const std::exception &exception) {
        error = exception.what();
      } catch (VkResult result) {
        error = "Vulkan error " + std::to_string(int(result));
      }
      skyFailure = error;
      skyActive = skyReady = false;
      std::fprintf(stderr, "NUMOS sky stopped: %s\n", error.c_str());
    };
    const bool numosActive =
        numosSky && skyReady && skySettings.enabled && skyUnavailable.empty() && skyFailure.empty();
    if (numosActive && numosSky->sun().active) {
      const auto &sun = numosSky->sun();
      for (int i = 0; i < 3; ++i) {
        light.direction[i] = sun.direction[i];
        light.radiance[i] = sun.radiance[i] * skySettings.radianceScale;
      }
      light.angularDiameterDegrees = sun.angularDiameterDegrees;
    } else if (numosActive) {
      // No NUMOS light is above the horizon.
      std::fill_n(light.radiance, 3, 0.f);
    }
#endif
    if (options.overrideLight) {
      float norm = std::hypot(options.lightDirection[0], options.lightDirection[1], options.lightDirection[2]);
      if (norm > 1e-6f)
        for (int i = 0; i < 3; ++i)
          light.direction[i] = options.lightDirection[i] / norm;
      for (int i = 0; i < 3; ++i)
        light.radiance[i] = options.lightColor[i] * options.lightIntensity;
    }
    const float diameter = options.sunAngularDiameter >= 0 ? options.sunAngularDiameter : light.angularDiameterDegrees;
    frame.sun[0] = std::tan(diameter * (3.14159265359f / 360.f));
    frame.sun[1] = denoiser && postSigma;
    configureBlueNoise(command, frame, options);
    frame.sun[2] = frame.sun[1] != 0 ? float(options.shadowDebug) : 0;
    const char *localDebug = std::getenv("REMIX_EMISSIVE_HIT_DISTANCE");
    frame.sun[3] = localDebug ? (std::strcmp(localDebug, "budget") == 0 ? 2.f : 1.f) : 0.f;
    std::copy_n(light.direction, 3, frame.direction);
    std::copy_n(light.radiance, 3, frame.radiance);
    frame.radiance[3] = light.volumetric; // the sun's scale in volumetric media (volume.glsl)
    if (options.sky)
      std::copy_n(resources.skyRadiance().data(), 3, frame.skyRadiance);
    if (options.sky && resources.dome().enabled) {
      const auto &dome = resources.dome();
      std::copy_n(dome.radiance.data(), 3, frame.skyRadiance);
      frame.skyRadiance[3] = -1; // Uniform authored dome also draws the background.
      for (unsigned row = 0; row < 3; ++row)
        for (unsigned col = 0; col < 3; ++col)
          frame.domeTransform[row][col] = dome.worldToLocal[col * 4 + row];
      if (dome.texture) {
        if (textures.size() >= PathTracer::textureLimit)
          platform::raiseLimit(textures.size(), PathTracer::textureLimit);
        // Nearest sampling showed every dome texel as a block on screen.
        auto material = resources.domeMaterial();
        frame.skyRadiance[3] = float(textures.size() + 1);
        textures.push_back(resources.sampledTexture(material, dome.texture, command));
        if (resources.textureSrgb(dome.texture.get()))
          srgbSlots.push_back(uint32_t(textures.size() - 1));
        auto fingerprint = dome.texture->fingerprint();
        append(&fingerprint, sizeof(fingerprint));
      }
    }
    // Light cookies: each slot's texture in this frame's texture table (+ 1).
    {
      const auto &cookies = resources.cookieTextures();
      std::vector<uint32_t> table(cookies.size());
      for (size_t i = 0; i < cookies.size(); ++i) {
        if (!cookies[i])
          continue;
        if (textures.size() >= PathTracer::textureLimit)
          platform::raiseLimit(textures.size(), PathTracer::textureLimit);
        table[i] = uint32_t(textures.size() + 1);
        textures.push_back(resources.sampledTexture(resources.cookieMaterial(), cookies[i], command));
        if (resources.textureSrgb(cookies[i].get()))
          srgbSlots.push_back(uint32_t(textures.size() - 1));
        auto fingerprint = cookies[i]->fingerprint();
        append(&fingerprint, sizeof(fingerprint));
      }
      if (lightCookies)
        retiredBuffers.push_back(std::move(lightCookies));
      if (!table.empty())
        hostBuffer(lightCookies, table.data(), table.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      frame.lightCookies = lightCookies ? lightCookies->address : 0;
    }
#if REMIX_HAS_NUMOS
    if (options.sky && numosActive) {
      const auto environment = numosSky->environment();
      if (environment.imageView && textures.size() < PathTracer::textureLimit) {
        const float scale = numosSky->environmentScale() * skySettings.radianceScale;
        std::fill_n(frame.skyRadiance, 3, scale);
        if (const float indirect = numosSky->indirectScale(); indirect > 0)
          frame.skySeen = 1 / indirect;
        frame.skyRadiance[3] = float(textures.size() + 1);
        for (unsigned row = 0; row < 3; ++row)
          for (unsigned col = 0; col < 4; ++col)
            frame.domeTransform[row][col] = col < 3 ? numosSky->domeTransform()[row][col] : 0.f;
        textures.push_back(environment);
        skyApplied = true;
      }
      const auto cloudShadow = numosSky->cloudShadow();
      if (cloudShadow.imageView && numosSky->sun().cloudShadowed && textures.size() < PathTracer::textureLimit) {
        std::copy_n(&numosSky->cloudShadowTransform()[0][0], 12, &frame.cloudShadow[0][0]);
        frame.cloudShadowConfig[0] = uint32_t(textures.size() + 1);
        frame.cloudShadowConfig[1] = sky::Renderer::cloudShadowSlices;
        textures.push_back(cloudShadow);
      }
    }
#endif
    // The sun and sky effects drawn over the frame are lit by.
    std::copy_n(frame.direction, 3, overlay.sunDirection);
    std::copy_n(frame.radiance, 3, overlay.sunRadiance);
    std::copy_n(frame.skyRadiance, 4, overlay.skyRadiance);
    overlay.environment = frame.skyRadiance[3] > 0 && size_t(frame.skyRadiance[3]) <= textures.size()
                              ? textures[size_t(frame.skyRadiance[3]) - 1]
                              : VkDescriptorImageInfo{};
    overlay.environmentSrgb =
        frame.skyRadiance[3] > 0 &&
        std::find(srgbSlots.begin(), srgbSlots.end(), uint32_t(frame.skyRadiance[3]) - 1) != srgbSlots.end();
    for (unsigned row = 0; row < 3; ++row)
      for (unsigned col = 0; col < 3; ++col)
        overlay.domeTransform[row][col] = frame.domeTransform[row][col];
    overlay.cloudShadow = frame.cloudShadowConfig[0] && frame.cloudShadowConfig[0] <= textures.size()
                              ? textures[frame.cloudShadowConfig[0] - 1]
                              : VkDescriptorImageInfo{};
    std::copy_n(&frame.cloudShadow[0][0], 12, &overlay.cloudShadowTransform[0][0]);
    overlay.cloudShadowSlices = frame.cloudShadowConfig[1];
    overlay.upAxis = std::min(options.volumetricUpAxis, 2u);
    // Role CUT (remixapi_InstanceInfoMaskEXT): the coverage of the groups
    // whose instances the camera does not see, drawn by the raster renderer
    // ahead of this frame's passes. Its sources are in no table: their
    // digest stands for them in the scene signature.
    if (const auto cut = resources.cutCoverage();
        cut.count && textures.size() + cut.count <= PathTracer::textureLimit) {
      frame.cutConfig[0] = uint32_t(textures.size() + 1);
      frame.cutConfig[1] = cut.count;
      std::copy_n(cut.slots, 4, frame.cutSlots);
      textures.insert(textures.end(), cut.images, cut.images + cut.count);
      append(&cut.digest, sizeof(cut.digest));
    }
    static_assert(PathTracer::textureLimit <= 32 * 128);
    for (const uint32_t slot : srgbSlots)
      frame.srgbTextures[slot >> 7][(slot >> 5) & 3] |= 1u << (slot & 31);
    // remixapi_InstanceInfoCameraCullingEXT: what the camera sees of the scene
    // is part of its signature (the flags applied, the visible set).
    configureCameraCulling(command, frame, options, resources);
    append(frame.cameraCull, sizeof(frame.cameraCull));
    if (frame.cameraLeaves)
      append(cameraCulling.leavesClusters, sizeof(cameraCulling.leavesClusters));
    frame.config[0] = options.samples;
    std::copy_n(resources.cameraMedium().data(), 4, frame.cameraMedium);
    {
      const auto &screens = resources.screenCameras();
      for (size_t slot = 0; slot < screens.size(); ++slot) {
        std::copy_n(screens[slot].data(), 16, &frame.screenCameras[slot][0][0]);
        if (screens[slot][3] != 0 && screens[slot] != lastScreenCameras[slot])
          frame.screenCameras[slot][0][3] += 2;
      }
      lastScreenCameras = screens;
      append(frame.screenCameras, sizeof(frame.screenCameras));
    }
    {
      // remixapi_MaterialInfoPortalEXT: the frame's open pairs. A pair whose
      // map changed restarts the history of what is seen through it (flag 2
      // on both sides).
      auto portals = scene::rayPortals(resources.draws());
      for (uint32_t index = 0; index < scene::rayPortalSlots; ++index) {
        const auto &slot = portals.slots[index];
        std::copy_n(slot.data(), 16, &frame.rayPortals[index][0][0]);
        if (slot[15] != 0 &&
            (slot != lastRayPortals.slots[index] || portals.slots[index ^ 1] != lastRayPortals.slots[index ^ 1]))
          frame.rayPortals[index][3][3] += 2;
      }
      frame.rayPortalConfig[0] = std::min(options.rayPortalTeleports, 8u);
      frame.rayPortalConfig[2] = std::min(options.rayPortalLightTeleports, 8u);
      // Some pair open: the sun's rays look for portals (sunThroughPortal).
      frame.rayPortalConfig[3] = 0;
      for (uint32_t index = 0; index < scene::rayPortalSlots; ++index)
        frame.rayPortalConfig[3] |= portals.slots[index][15] != 0 ? 1u : 0u;
      const float exitOffset = std::max(options.rayPortalExitOffset, 0.f);
      std::memcpy(&frame.rayPortalConfig[1], &exitOffset, 4);
      std::copy(portals.planes.begin(), portals.planes.end(), frame.rayPortalPlanes);
      trace::g_rayPortalState = {portals.surfaces, portals.pairs, portals.duplicates, frame.rayPortalConfig[0],
                                 denoiser && psrCompute && options.rasterPrimary};
      // The maps of the previous traced frame, for reprojecting what is seen
      // through a pair that moved (after a reset, this frame's: no motion).
      const auto &previous = history.reset() ? portals : lastRayPortals;
      for (uint32_t index = 0; index < scene::rayPortalSlots; ++index)
        std::copy_n(previous.slots[index].data(), 16, &frame.previousRayPortals[index][0][0]);
      lastRayPortals = portals;
      append(frame.rayPortals, sizeof(frame.rayPortals));
      append(frame.rayPortalConfig, sizeof(frame.rayPortalConfig));
      append(frame.rayPortalPlanes, sizeof(frame.rayPortalPlanes));
    }
    {
      // remixapi_DrawVolumeShaftsEXT: the nearest volumeShaftSlots shafts
      // (none culled by direction: one behind the eye can still reach past it).
      const auto &shafts = resources.volumeShafts();
      const float noDirection[3] = {};
      const auto chosen = trace::selectVolumeShafts(shafts, frame.eye, noDirection);
      for (uint32_t slot = 0; slot < chosen.size(); ++slot)
        trace::packVolumeShaft(shafts[chosen[slot]], frame.volumeShafts[slot]);
      frame.volumeShaftConfig[0] = uint32_t(chosen.size());
      append(frame.volumeShafts, sizeof(float) * 20 * chosen.size());
      append(frame.volumeShaftConfig, sizeof(frame.volumeShaftConfig));
    }
    {
      // Physics effects (scene::FlowRender): Flow's boxes of fire and smoke,
      // their cells in this frame slot's buffer (a frame in flight keeps its own).
      const auto &flow = resources.flowRender();
      frame.flowConfig[0] = 0;
      frame.flowCells = 0;
      // (What the volumes hold on to is this slot's until its frame is done.)
      flowVolumes = flow.volumes;
      size_t bytes = 0;
      for (const auto &volume : flow.volumes)
        if (volume)
          bytes += (volume->cells.size() + volume->bricks.size()) * sizeof(uint32_t);
      if (bytes) {
        const bool renewed = !flowCells || flowCells->host || flowCells->size < bytes;
        if (renewed) {
          if (flowCells)
            retiredBuffers.push_back(std::move(flowCells));
          flowCells = buffer(bytes + bytes / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             false, true);
        }
        const bool copy = renewed || flowCellsVersion != flow.version;
        frame.flowCells = flowCells->address;
        uint32_t boxes = 0;
        size_t first = 0; // the volume's first word in the buffer
        for (size_t kind = 0; kind < flow.volumes.size(); ++kind) {
          const auto &volume = flow.volumes[kind];
          if (!volume || volume->cells.empty())
            continue;
          if (copy) {
            // The maps, each box's told where its bricks are: where Flow
            // wrote them, or after the maps.
            flowMaps = volume->cells;
            const uint64_t address = volume->address ? volume->address
                                                     : flowCells->address + (first + flowMaps.size()) * sizeof(uint32_t);
            for (const auto &box : volume->boxes)
              std::memcpy(&flowMaps[box.offset - scene::flowMapPrefix], &address, sizeof(address));
            const auto put = [&](const std::vector<uint32_t> &words, size_t at) {
              if (words.empty())
                return;
              const size_t size = words.size() * sizeof(uint32_t);
              const VkBufferCopy region = {
                  .srcOffset = stage(words.data(), size), .dstOffset = at * sizeof(uint32_t), .size = size};
              vkCmdCopyBuffer(command, staging.buffer->handle, flowCells->handle, 1, &region);
            };
            put(flowMaps, first);
            put(volume->bricks, first + flowMaps.size());
          }
          for (size_t i = 0; i < volume->boxes.size() && boxes < scene::flowVolumeSlots; ++i) {
            const auto &box = volume->boxes[i];
            const auto &glow = volume->glows[i];
            auto &slot = frame.flowBoxes[boxes];
            auto &medium = frame.flowMedia[boxes++];
            medium[0] = kind == 2 ? -flow.media[kind].density : flow.media[kind].density; // (below 0: marked)
            uint32_t albedo = 0;
            for (int c = 0; c < 3; ++c)
              albedo |= uint32_t(std::lround(std::clamp(flow.media[kind].colour[c], 0.f, 1.f) * 255)) << (8 * c);
            std::memcpy(&medium[1], &albedo, 4);
            medium[2] = std::max(flow.media[kind].soot, 0.f);
            for (int a = 0; a < 3; ++a) {
              slot[0][a] = box.min[a], slot[1][a] = box.max[a];
              slot[3][a] = glow.power[a], slot[4][a] = glow.centre[a];
            }
            slot[4][3] = glow.radius;
            const uint32_t offset = uint32_t(first) + box.offset;
            auto unorm = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 65535)); };
            const uint32_t shape = unorm(box.contrast / 8) | unorm(box.meanSmoke / 16) << 16;
            std::memcpy(&slot[0][3], &box.dims[0], 4);
            std::memcpy(&slot[1][3], &box.dims[1], 4);
            std::memcpy(&slot[2][0], &box.dims[2], 4);
            std::memcpy(&slot[2][1], &offset, 4);
            std::memcpy(&slot[3][3], &shape, 4);
          }
          first += volume->cells.size() + volume->bricks.size();
        }
        if (copy) {
          barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
          flowCellsVersion = flow.version;
        }
        frame.flowConfig[0] = boxes;
        frame.flowConfig[1] = std::clamp(flow.marchSteps, 4u, 256u);
        std::memcpy(&frame.flowConfig[2], &flow.temperatureMax, 4);
        const float metersPerUnit = options.sceneScale;
        std::memcpy(&frame.flowConfig[3], &metersPerUnit, 4);
        std::copy_n(frame.flowMedia[0], 4, frame.flowMedium);
        for (uint32_t i = 0; i < scene::flowEmissionEntries; ++i)
          std::copy(flow.emission[i].begin(), flow.emission[i].end(), frame.flowEmission[i]);
        // The volume changes every simulation step: the scene with it.
        append(&flow.version, sizeof(flow.version));
        append(frame.flowBoxes, sizeof(frame.flowBoxes[0]) * boxes);
        append(frame.flowMedia, sizeof(frame.flowMedia[0]) * boxes);
      }
      append(frame.flowConfig, sizeof(frame.flowConfig));
    }
    if (configureWater(command, frame, options, resources))
      append(&water.frames, sizeof(water.frames)); // it moves: the scene changed
    append(&blood.changes, sizeof(blood.changes)); // blood that ran or dried
    frame.upAxis = float(std::min(options.volumetricUpAxis, 2u));
    static const auto animationStart = std::chrono::steady_clock::now();
    if (flags.usesAnimationTime && !options.accumulate) {
      // Keep the shared material clock available to portal rims and film flow.
      // Progressive references freeze it so successive samples agree.
      const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - animationStart).count();
      frame.animationTime = float(std::fmod(seconds, 4096.0));
    }
    if (options.caustics && options.causticsStrength > 0) {
      const uint64_t strength = uint64_t(std::lround(std::clamp(options.causticsStrength, 0.f, 1.f) * 255));
      const uint64_t contrast = uint64_t(std::lround(std::clamp(options.causticsContrast, 0.f, 7.96875f) * 32));
      const uint64_t depth = uint64_t(trace::detail::halfBits(options.causticsDepth / options.sceneScale));
      frame.caustics = strength | contrast << 8 | depth << 16;
    }
    frame.config[1] = options.bounces;
    frame.target[0] = extent.width;
    frame.target[1] = extent.height;
    // Bits 0/1: TLAS bindings 0/1 non-empty (the combined TLAS is bound to
    // both and queried once, through binding 0); bit 2: cull back faces (only
    // one-sided instances enable it, see trace::instanceFlags).
    const bool staticInstances = !tables.staticInputs().empty(), dynamicInstances = !tables.dynamicInputs().empty();
    frame.target[2] =
        (topCombined ? uint32_t(staticInstances || dynamicInstances)
                     : uint32_t(staticInstances) | uint32_t(dynamicInstances) << 1) |
        uint32_t(faceCulling) << 2 |
        // What the backs of one-sided surfaces stop (passesBacks, pathtrace.comp).
        (options.solidBackFaces >= 1 ? 128u : 0u) | (options.solidBackFaces >= 2 ? 256u : 0u) |
        (options.traversalDebug == 1   ? 8u
         : options.traversalDebug == 2 ? 16u
                                       : 0u) |
        // Forced two-state micromaps for shadow rays (shadowFlags, pathtrace.comp).
        (options.opacityMicromaps && micromapLevelLimit
             ? (options.shadowMicromap2State >= 1 ? 32u : 0u) | (options.shadowMicromap2State >= 2 ? 64u : 0u)
             : 0u);
    frame.target[3] = options.rasterPrimary;
    // Reserved private word; included in scene-change detection. Raw/reference
    // and multi-sample rendering retain one estimator at every surface pixel.
    frame.jitter[2] = options.waterIndirectReuse && options.indirectClamp == 0 && denoiser && (postTaa || upscaler) &&
                      !options.accumulate && options.samples == 1 && options.bounces > 0;
    frame.firefly[0] = options.localDirectClamp;
    frame.firefly[1] = options.indirectClamp;
    frame.subsurfaceUnits = options.subsurfaceProfileScale / options.sceneScale;
    frame.subsurfaceThickness = options.subsurfaceThicknessScale;
    frame.pathConfig[0] = rouletteActive;
    frame.pathConfig[1] = options.rouletteMinBounces;
    frame.pathConfig[2] = (options.translucentIndirect ? 1u : 0u) | (options.sheetLocalLights ? 2u : 0u) |
                          (options.layerReuse ? 4u : 0u) | (options.shortSheetPaths ? 8u : 0u) |
                          std::clamp(options.skySamples, 1u, 16u) << 8 |
                          std::clamp(std::min(options.sheetSkySamples, options.skySamples), 1u, 16u) << 16 |
                          std::clamp(std::min(options.sheetLocalSamples, options.localSamples), 1u, 16u) << 24 |
                          (options.sheetPathRoulette ? 1u << 29 : 0u);
    // Bits 0-7: the instance mask of shadow, light-visibility and bounce rays
    // (view models, reflection-only bodies and ray portal openings never;
    // blended layers unless skipBlendedSecondaryRays is off). Bit 8: a traced view model is in the frame (camera rays
    // look for it first; see cameraHit). Bit 9: thin films are off (scene.glsl filmed).
    frame.pathConfig[3] = (options.skipBlendedSecondaryRays ? 0xffu & ~uint32_t(trace::blendedInstanceMask) : 0xffu) &
                          ~uint32_t(trace::viewModelInstanceMask) & ~uint32_t(trace::reflectionOnlyInstanceMask) &
                          ~uint32_t(trace::reflectionOnlyBlendedInstanceMask) &
                          ~uint32_t(trace::cameraOnlyInstanceMask);
    if (prepared.viewModel)
      frame.pathConfig[3] |= 0x100u;
    if (!options.iridescence)
      frame.pathConfig[3] |= 0x200u;
    if (!options.subsurface)
      frame.pathConfig[3] |= 0x400u; // subsurface scattering off (scene.glsl subsurfaced)
    if (!options.subsurfaceDiffusionProfile)
      frame.pathConfig[3] |= 0x800u;
    if (!options.subsurfaceThinOpaque)
      frame.pathConfig[3] |= 0x1000u;
    if (!options.subsurfaceTextureMaps)
      frame.pathConfig[3] |= 0x2000u; // subsurface maps off (pathtrace.comp surfaceSubsurface)
    if (!options.subsurfaceTransmission)
      frame.pathConfig[3] |= 0x4000u; // a profile's far side off (subsurface.glsl)
    if (resources.cameraMediumFog())
      frame.pathConfig[3] |= 0x8000u; // the camera's medium is a fog body (pathtrace.comp cameraMedium)
    if (options.playerModelShadows)
      frame.pathConfig[3] |= 0x10000u; // reflection-only instances cast shadows (scene.glsl shadowMask)
    if (options.diffuseUnderReflection)
      frame.pathConfig[3] |= 0x20000u; // the diffuse lobe's share by the view (brdf.glsl diffuseShare)
    // SCCR displacement (relief.glsl). Off, or without a displaced material
    // in the scene, every word stays zero. With shell tracing on, layer 1
    // takes world-unit depth and a zero plane at the top of the field, as the
    // shell's prisms do.
    if (const auto &d = options.displacement; displacementActive) {
      const bool shell = d.shellActive();
      frame.reliefConfig[0] = 1u | (d.enableDepthOffset ? 2u : 0u) | (d.enableStableFrame ? 4u : 0u) |
                              (d.enableDirectLighting ? 8u : 0u) | (d.enableIndirectLighting ? 16u : 0u) |
                              (d.enableIndirectHit ? 32u : 0u) | (d.shell.foldGuard ? 64u : 0u) |
                              (d.shell.shadows ? 128u : 0u) | (d.enablePSR ? 512u : 0u) | (d.mode == 1 ? 1024u : 0u);
      // Shell shadows may take cone steps only when every cone is
      // conservative (scene::relief::Maps::conservative): coarse cones only,
      // or generated without a ray walk. Decided from the settings, as the
      // registry seen here may be a frame copy without the maps.
      if (shell && (d.coneMap.quality == 1 || d.coneMap.rayStepsPerCandidate == 0))
        frame.reliefConfig[0] |= 256u;
      frame.reliefConfig[1] = std::min(d.coneSteps, 255u) | std::min(d.binarySteps, 255u) << 8 |
                              std::min(d.coneShadowSteps, 255u) << 16 | std::min(d.indirectShadowSteps, 255u) << 24;
      frame.reliefConfig[2] = std::clamp(d.maxIterations, 1u, 0xffffu) | std::min(d.shell.maxSteps, 0xffffu) << 16;
      frame.reliefConfig[3] = std::min(d.shell.maxPrisms, 255u) | std::min(d.shell.maxShadowPrisms, 255u) << 8;
      frame.reliefDepth[0] = d.displacementFactor * d.displacementInFactor;
      frame.reliefDepth[1] = d.displacementFactor * d.displacementOutFactor;
      frame.reliefDepth[2] = d.referenceWorldUnitsPerUv;
      frame.reliefDepth[3] = d.enableWorldUnitDepth || shell ? d.maxWorldUnitDepthScale : 1.f;
      frame.reliefParams[0] = d.enableStepLod ? d.stepLodScale : 0.f;
      frame.reliefParams[1] = d.enableCurvatureCorrection ? d.curvatureScale : 0.f;
      frame.reliefParams[2] = shell ? 1.f : d.zeroPlane;
      frame.reliefParams[3] = d.indirectShadowFootprintScale;
      frame.reliefShell[0] = shell ? d.shell.maxDistance : 0.f;
    }
    append(&frame, sizeof(frame));
    append(&options.localFireflyFilter, sizeof(options.localFireflyFilter));
    append(&options.translucencyDenoiser, sizeof(options.translucencyDenoiser));
    append(&options.translucencyReuse, sizeof(options.translucencyReuse));
    append(&lightBvh.generation, sizeof(lightBvh.generation));
    append(&integrator, sizeof(integrator));
    append(&options.validation, sizeof(options.validation));
    append(&options.localGuiding, sizeof(options.localGuiding));
    append(&options.shadowEarlyOut, sizeof(options.shadowEarlyOut));
    append(&options.emissiveSolidAngleSampling, sizeof(options.emissiveSolidAngleSampling));
    append(&emissionMode, sizeof(emissionMode));
    append(&options.fsrSharpness, sizeof(options.fsrSharpness));
    append(&options.neuralUplift, sizeof(options.neuralUplift));
    append(&options.neuralUpliftPasses, sizeof(options.neuralUpliftPasses));
    append(&options.neuralUpliftPreset, sizeof(options.neuralUpliftPreset));
    append(&options.neuralUpliftStyle, sizeof(options.neuralUpliftStyle));
    append(&options.neuralUpliftIntensity, sizeof(options.neuralUpliftIntensity));
    append(&options.neuralUpliftStyleStrength, sizeof(options.neuralUpliftStyleStrength));
    append(&options.neuralUpliftLocalStructureStrength, sizeof(options.neuralUpliftLocalStructureStrength));
    append(&options.neuralUpliftSkinStructureStrength, sizeof(options.neuralUpliftSkinStructureStrength));
    append(&options.neuralUpliftAutoMask, sizeof(options.neuralUpliftAutoMask));
    append(&options.neuralUpliftDepthInverted, sizeof(options.neuralUpliftDepthInverted));
    append(&options.neuralUpliftMotionVectorScale, sizeof(options.neuralUpliftMotionVectorScale));
    append(&options.neuralUpliftFeatureId, sizeof(options.neuralUpliftFeatureId));
    currentTraceOptions = options;
    const uint64_t cacheSettings[] = {
        options.sharcReset,          options.sharcCapacityLog2,       options.sharcSceneScale,
        options.sharcDownscale,      options.sharcAccumulationFrames, options.sharcStaleFrames,
        options.sharcMotionFrames,   options.sharcMaxUpdatePaths,     options.sharcDynamicSurfaces,
        options.sharcGlossySurfaces, options.sharcFootprintTest,      options.sharcAdditiveLayers};
    append(cacheSettings, sizeof(cacheSettings));
    append(&options.sharcFireflyClamp, sizeof(options.sharcFireflyClamp));
    const auto temporalEpoch = resources.temporalEpoch();
    append(&temporalEpoch, sizeof(temporalEpoch));
    lap(breakdown.lightingMilliseconds);
    configureSharc(frame, options, temporalEpoch, tables.staticBytes(), tables.staticGeneration(),
                   tables.dynamicBytes(), hasCacheReceivers);
    lap(breakdown.sharcMilliseconds);
    // Equal signatures stay interchangeable: keep the newest, whose prefix is
    // the one kept (an older prefix would otherwise stay alive with it).
    const bool sceneChanged = !signature.equal(lastScene);
    lastScene = std::move(signature);
    if (sceneChanged || history.reset())
      reconstructionWarmFrames = 0;
    // An unchanged world can reuse its cached output once both histories are warm.
    // The host's paint is no part of the signature: it is drawn while there is
    // any, and the first frame without it is traced.
    // The NUMOS sky moves on its own (wind, the clock, weather, lightning), takes
    // its settings and compiles its shaders only where it is recorded, below; none
    // of that is in the signature. While it is on, and for the frame after it was
    // turned off, the frame is traced.
#if REMIX_HAS_NUMOS
    const bool skyRuns = skyActive || (skySettings.enabled && skyUnavailable.empty() && skyFailure.empty());
#else
    const bool skyRuns = false;
#endif
    if (!sceneChanged && !skyRuns && !surfacePaint.view && !surfacePainted && !profileEveryFrame &&
        !std::getenv("REMIX_PATH_LINEAR_CAPTURE") && !options.accumulate && !debugView &&
        !postProcessing->needsGuide() && denoiser && !denoiser->statistics().redrawRequested && !history.reset() &&
        !((upscaler || options.neuralUplift) && reconstructionWarmFrames < 128) &&
        !(sharc.stats.active && sharc.hasReceivers && sharc.warmFrames < 2 * options.sharcAccumulationFrames))
      return;
    if (sceneChanged) {
      ++stats.sceneGeneration;
      stats.accumulationCount = 0;
    }
    // Optical values are already in the material signature. The per-slot
    // upload address is independent of the scene and can rotate every frame.
    if (!optical.empty()) {
      hostBuffer(sheetMaterials, optical.data(), optical.size() * sizeof(trace::SheetMaterial),
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      frame.sheetMaterials = sheetMaterials->address;
    }
    lap(breakdown.signatureMilliseconds);
    if (options.accumulate != bool(stats.accumulationEnabled))
      stats.accumulationCount = 0;
    if (!options.accumulate || stats.accumulationCount >= 1048576)
      stats.accumulationCount = 0;
    const bool localBlueNoise = (uint32_t(frame.jitter[3]) & 2u) != 0;
    const bool localSettingsChanged = frame.localScale[0] != previousLocalIntensity ||
                                      frame.localScale[1] != previousLocalRange ||
                                      localBlueNoise != previousLocalBlueNoise;
    // Only estimator changes shorten the local-light history. Lighting changes
    // (flickering, animated or switched lights) are left to NRD's per-pixel
    // anti-lag: a scene-wide reset on every flicker kept the whole screen's
    // local lighting at two accumulated frames.
    if (localSettingsChanged || (frame.localConfig[3] & 0x80000000u) != previousLocalAdaptive)
      localResponsiveFrames = 8;
    else if (localResponsiveFrames)
      --localResponsiveFrames;
    previousLocalIntensity = frame.localScale[0];
    previousLocalRange = frame.localScale[1];
    previousLocalBlueNoise = localBlueNoise;
    previousLocalAdaptive = frame.localConfig[3] & 0x80000000u;
    temporalFrame = {};
    // NRD's hit-distance scale A is in meters (3 m); B and C are unitless.
    temporalFrame.hitDistance[0] = 3.f / options.sceneScale;
    // The frame's draws, and the static set's when it is traced from its units.
    const bool staticUnits = prepared.staticUnits;
    temporalFrame.shadow[2] = (staticUnits && statics.livePbrSurfaces()) ||
                              std::any_of(resources.draws().begin(), resources.draws().end(),
                                          [](const auto &draw) { return draw.traced() && draw.material->pbr; });
    temporalFrame.shadow[3] = (staticUnits && statics.liveSurfaces() > statics.livePbrSurfaces()) ||
                              std::any_of(resources.draws().begin(), resources.draws().end(),
                                          [](const auto &draw) { return draw.traced() && !draw.material->pbr; });
    // Table entries with blending enabled (state[3] bit 1): blended geometry.
    // Not with DLSS RR, which denoises the composed frame: the filter before
    // it cost more (35 against 33 ms over water at 1080p) for no visible gain.
    temporalFrame.translucency[0] =
        denoiser && postReblur && !rrActive() && options.translucencyDenoiser && hasBlendedGeometry;
    temporalFrame.translucency[1] = denoiser && postReblur && !rrActive() && options.translucencyReuse &&
                                    options.bounces > 0 && options.indirectClamp == 0 && !debugView &&
                                    hasBlendedGeometry;
    // Bit 0: mirrors replace their pixels; bit 1: the pass ran (its screen and
    // portal records in psrMirror are this frame's); bit 2: optical glass and
    // water replace their pixels deterministically (primary transmission +
    // secondary reflection/fog). Bit 3: the G-buffer's displacement record can
    // name the triangle of a surface put in a pixel (pathtrace.comp replacedRecord).
    // (The view of the traced scene against the raster needs the G-buffer as it was drawn.)
    const bool replaces = denoiser && psrCompute && options.rasterPrimary && debugView != sceneAgainstRasterView;
    viewEffectsValid = replaces;
    temporalFrame.translucency[2] = replaces ? (options.primarySurfaceReplacement ? 1u : 0u) | 2u | 8u |
                                                   (options.translucentPsr && !options.accumulate ? 4u : 0u)
                                             : 0u;
    temporalFrame.local[0] = denoiser && postLocalDenoise;
    temporalFrame.local[1] = frame.localConfig[0];
    temporalFrame.local[2] = localResponsiveFrames;
    if (std::getenv("REMIX_EMISSIVE_DIAGNOSTICS"))
      std::fprintf(stderr,
                   "EMISSION mode=%u sources=%zu raw_delta=%.6f filtered_delta=%.6f response=%u "
                   "generation=%llu visibility=%llu\n",
                   emissionMode, emissionHistory.size(), emissionHistory.rawChange, emissionHistory.filteredChange,
                   localResponsiveFrames, static_cast<unsigned long long>(lightBvh.lightingGeneration),
                   static_cast<unsigned long long>(lightBvh.visibilityGeneration));
    temporalFrame.local[3] = frame.splitLocal[0];
    for (unsigned i = 0; i < 2; ++i) {
      const auto &family = i ? emissiveBvh : torchBvh;
      if (previousFamilyGeneration[i] != family.builds || localSettingsChanged || history.reset())
        familyResponsive[i] = 8;
      else if (familyResponsive[i])
        --familyResponsive[i];
      previousFamilyGeneration[i] = family.builds;
      temporalFrame.families[i] = frame.splitLocal[i + 1];
      temporalFrame.families[i + 2] = familyResponsive[i];
    }
    if (!splitFamilies) {
      temporalFrame.families[0] = frame.localConfig[0];
      temporalFrame.families[1] = 0;
      temporalFrame.families[2] = localResponsiveFrames;
      temporalFrame.families[3] = 0;
    }
    temporalFrame.view = resources.view();
    temporalFrame.inverseCamera = frame.inverseCamera;
    pendingCamera = frame.camera;
    pendingProjection = resources.projection();
    temporalFrame.previousView = history.reset() ? resources.view() : previousView;
    temporalFrame.previousCamera = history.reset() ? frame.camera : previousCamera;
    temporalFrame.previousInverseCamera = scene::inverse(temporalFrame.previousCamera);
    auto halton = [](uint32_t n, uint32_t base) {
      float value = 0, scale = 1.f / base;
      while (n) {
        value += float(n % base) * scale;
        n /= base;
        scale /= base;
      }
      return value - .5f;
    };
    // Camera jitter needs a resolve. NRD filters indirect lighting, not primary
    // coverage; raw and NRD-only rendering must use stable pixel centers.
    if (options.accumulate || (denoiser && postTaa)) {
      temporalFrame.jitter[0] = halton(uint32_t(sequence % 16) + 1, 2);
      temporalFrame.jitter[1] = halton(uint32_t(sequence % 16) + 1, 3);
    }
    if (upscaler)
      upscale::jitter(temporalFrame.jitter, sequence, extent, displayExtent);
    geometryJitter[0] = geometryJitter[1] = 0;
    if (upscaler && geometryFramebuffer) {
      upscale::jitter(geometryJitter, sequence, geometryExtent, displayExtent);
      // The lighting's samples move with the geometry's: each geometry pixel
      // keeps its place among the lit pixels around it, so what it takes from
      // them does not change from frame to frame (a jitter of the lighting's
      // own moved every pixel's weights, albedo ratios and edge fallbacks).
      if (options.lightingScaleDebug != 3) {
        temporalFrame.jitter[0] = geometryJitter[0] * float(extent.width) / float(geometryExtent.width);
        temporalFrame.jitter[1] = geometryJitter[1] * float(extent.height) / float(geometryExtent.height);
      }
    }
    std::copy_n(temporalFrame.jitter, 2, frame.jitter);
#if REMIX_HAS_NUMOS
    skyActive = false;
    if (skySettings.enabled && skyUnavailable.empty() && skyFailure.empty())
      guardSky([&] {
        if (!numosSky) {
          numosSky = std::make_shared<sky::Renderer>(physical, device);
          numosSky->selectFrame(frameIndex);
        }
        numosSky->setSettings(skySettings, skyControl);
        sky::FrameDescription description{
            .view = resources.view(),
            .projection = resources.projection(),
            .previousView = temporalFrame.previousView,
            .previousProjection = history.reset() ? resources.projection() : previousProjection,
            .jitter = {temporalFrame.jitter[0], temporalFrame.jitter[1]},
            .renderWidth = extent.width,
            .renderHeight = extent.height,
            .outputWidth = displayExtent.width,
            .outputHeight = displayExtent.height,
            .metersPerUnit = options.sceneScale,
            .upAxis = options.volumetricUpAxis,
            .cameraCut = history.reset() || !skyReady,
            .lamps = options.localLights ? std::span<const scene::SphereLight>(sphereInput)
                                         : std::span<const scene::SphereLight>(),
            .radianceScale = skySettings.radianceScale};
        // The combined TLAS, or the static one (the world) without it.
        if (const auto &accel = tlas[topCombined ? 2 : 0].accel)
          description.scene = accel->handle;
        gpu::GpuScope scope(command, "NUMOS sky");
        skyActive = numosSky->record(command, description);
        skyReady |= skyActive;
        skyReason = numosSky->status();
        std::lock_guard lock(skyStateMutex);
        skyState = numosSky->state();
        skyState.active = skyActive;
      });
    else {
      // A sky enabled again starts from its own next frame, not a stale one.
      skyReady = false;
      skyReason = skySettings.enabled ? "" : "Off.";
      std::lock_guard lock(skyStateMutex);
      skyState = {};
    }
#endif
    temporalFrame.jitter[2] = history.reset() ? temporalFrame.jitter[0] : previousJitter[0];
    temporalFrame.jitter[3] = history.reset() ? temporalFrame.jitter[1] : previousJitter[1];
    temporalFrame.hitDistance[3] = rrActive() ? 1.f : 0.f;
    temporalFrame.motion[0] = options.movingHistoryStart;
    temporalFrame.motion[1] = options.movingHistoryEnd;
    temporalFrame.motion[2] = options.movingIndirectHistory;
    temporalFrame.motion[3] = options.movingLocalHistory;
    temporalFrame.motionGradient[0] = options.movingNeighborHistory;
    temporalFrame.motionGradient[1] = options.movingGradients;
    temporalFrame.motionGradient[2] = options.movingLightTolerance;
    temporalFrame.motionGradient[3] = options.sceneScale / options.movingLightScale;
    temporalFrame.motionNoise[0] = options.movingGradientNoise;
    temporalFrame.motionNoise[1] = options.taaMotionRate;
    temporalFrame.flags[0] = history.reset() || frame.sun[2] != previousSun[7];
    temporalFrame.flags[1] = postReblur;
    temporalFrame.flags[2] = postTaa;
    temporalFrame.flags[3] = denoiser ? uint32_t(denoiser->statistics().renderedFrames % 2) : 0;
    temporalFrame.target[0] = extent.width;
    temporalFrame.target[1] = extent.height;
    temporalFrame.target[2] = previousSeed;
    temporalFrame.target[3] = options.samples;
    temporalFrame.timing[0] =
        previousTime.time_since_epoch().count()
            ? std::clamp(float(std::chrono::duration<double, std::milli>(pendingTime - previousTime).count()), 1.f,
                         1000.f)
            : 16.6667f;
    temporalFrame.timing[1] = options.validation;
    temporalFrame.timing[2] = sceneChanged;
    temporalFrame.timing[3] = float(debugView);
    for (int i = 0; i < 3; ++i) {
      temporalFrame.sun[i] = -frame.direction[i];
      pendingSun[i] = frame.direction[i];
      pendingSun[i + 3] = frame.radiance[i];
    }
    pendingSun[6] = diameter;
    pendingSun[7] = frame.sun[2];
    pendingSun[8] = (uint32_t(frame.jitter[3]) & 1u) != 0;
    temporalFrame.sun[3] = frame.sun[1];
    // Abrupt sun changes invalidate only SIGMA. Ordinary time/weather changes
    // keep both denoisers' histories and the existing lighting confidence path.
    float directionDelta = 0, radianceDelta = 0, previousRadiance = 0;
    for (int i = 0; i < 3; ++i) {
      directionDelta += (pendingSun[i] - previousSun[i]) * (pendingSun[i] - previousSun[i]);
      radianceDelta += std::abs(pendingSun[i + 3] - previousSun[i + 3]);
      previousRadiance += previousSun[i + 3];
    }
    temporalFrame.shadow[0] = directionDelta > .01f || radianceDelta > std::max(.1f, previousRadiance * .5f) ||
                              diameter != previousSun[6] || pendingSun[8] != previousSun[8];
    temporalFrame.shadow[1] = uint32_t(frame.sun[2]);
    frame.lightNodes = lightNodes ? lightNodes->address : 0;
    frame.lightEmitters = lightEmitters ? lightEmitters->address : 0;
    const bool visibilityActive = localIlluminationActive && visibilityTable && visibilityNodes && visibilityLeaves;
    frame.visibilityNodes = visibilityActive ? visibilityNodes->address : 0;
    frame.visibilityLeaves = visibilityActive ? visibilityLeaves->address : 0;
    frame.visibilityTable = visibilityActive ? visibilityTable->address : 0;
    frame.visibilityConfig[0] = lightVisibility.rowWords();
    frame.visibilityConfig[2] = lightVisibility.tableNodes();
    // Lights that changed since the previous frame: the local denoiser drops
    // history where they changed the light (a turning flashlight's trail).
    {
      static const std::vector<scene::MovedLight> none;
      const auto &moved = options.localHistoryConfidence ? lightBvh.moved() : none;
      if (movedLights)
        retiredBuffers.push_back(std::move(movedLights));
      if (!moved.empty() && deviceLocalScene)
        movedLights =
            upload(command, moved.data(), moved.size() * sizeof(moved[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      else if (!moved.empty())
        hostBuffer(movedLights, moved.data(), moved.size() * sizeof(moved[0]), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      frame.movedLights = movedLights ? movedLights->address : 0;
      frame.visibilityConfig[1] = uint32_t(moved.size());
    }
    // IES profiles: uploaded when one is added (they are never changed).
    if (const auto ies = resources.iesProfiles(); ies != iesUploaded) {
      if (iesBuffer)
        retiredBuffers.push_back(std::move(iesBuffer));
      if (ies && !ies->empty()) {
        if (deviceLocalScene)
          iesBuffer = upload(command, ies->data(), ies->size() * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        else {
          std::unique_ptr<Buffer> host;
          hostBuffer(host, ies->data(), ies->size() * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
          iesBuffer = std::move(host);
        }
      }
      iesUploaded = ies;
    }
    frame.iesProfiles = iesBuffer ? iesBuffer->address : 0;
    // Classify the empty space just above a shading point (2 cm).
    frame.visibilityProbe[0] = .02f / options.sceneScale;
    // Paint lies at most this far above its receiver (5 cm; Source lifts 0.1 in).
    frame.visibilityProbe[1] = .05f / options.sceneScale;
    // Texture footprints are measured in output pixels: an upscaled frame
    // samples finer mips (render/output size, the usual upscaler mip bias).
    frame.visibilityProbe[3] = options.rayOffset;
    frame.visibilityProbe[2] = upscaler && displayExtent.height && extent.height < displayExtent.height
                                   ? float(extent.height) / float(displayExtent.height)
                                   : 1.f;
    frame.torchNodes = torchNodes ? torchNodes->address : 0;
    frame.torchEmitters = torchEmitters ? torchEmitters->address : 0;
    frame.emissiveNodes = emissiveNodes ? emissiveNodes->address : 0;
    frame.emissiveEmitters = emissiveEmitters ? emissiveEmitters->address : 0;
    configureLightGuiding(frame, options);
    configureSkyGuiding(frame, options);
    configureRestir(frame, options, extent);
    configureLocalProbes(frame, options, extent);
    configureRegir(frame, options);
    configureOrca(frame, options);
    if (options.pbrLocalReuse) {
      const uint32_t settings[] = {options.localSamples,
                                   options.emissiveCandidates,
                                   options.sphereCandidates,
                                   uint32_t(options.adaptiveLocalSampling),
                                   uint32_t(options.localGuiding),
                                   options.separateLocalLighting,
                                   uint32_t(options.emissiveSolidAngleSampling),
                                   uint32_t(localBlueNoise)};
      reuseSignature = hashBytes(settings, sizeof(settings), reuseSignature);
    }
    configurePbrReuse(command, frame, options, reuseSignature,
                      tables.dynamicInputs().empty() && temporalFrame.local[2] == 0 && !history.reset());
    const bool querySharc = sharc.stats.active && (sharc.hasReceivers || options.sharcDebug);
    configureIndirect(frame, options, querySharc);
    {
      // The split primary's results (rtx.native.pathtrace.splitPrimary): the
      // denoised opaque pass, densely launched; after the pixels' elements,
      // the listed launch's arguments and pixels (pathtrace.comp PrimaryLocals).
      frame.primaryLocal = 0;
      if (options.splitPrimary && denoiser && !options.sparseRendering) {
        const VkDeviceSize pixels = VkDeviceSize(extent.width) * extent.height;
        const VkDeviceSize bytes = pixels * 48 + 16 + (pixels + 3) / 4 * 16;
        if (!primaryLocal || primaryLocal->size < bytes) {
          auto next = buffer(bytes,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             false);
          if (primaryLocal)
            retiredBuffers.push_back(std::move(primaryLocal));
          primaryLocal = std::move(next);
        }
        frame.primaryLocal = primaryLocal->address;
      } else if (primaryLocal) {
        retiredBuffers.push_back(std::move(primaryLocal));
      }
    }
    {
      // The sheet lighting pass's transport, then the camera fog pass's, then
      // the front sheets' records (pathtrace.comp SheetBodies) and, with the
      // sheet resolve, the surfaces behind them (SheetBehinds, 80 bytes a
      // pixel), which the front guides pass leaves.
      // (Its records need none of the translucency denoiser's images: the
      // front guides pass leaves them with that denoiser off as well.)
      const bool sheetResolve =
          options.sheetResolve && denoiser && hasBlendedGeometry && options.rasterPrimary && !debugView;
      frame.sparseConfig[2] = sheetResolve;
      const VkDeviceSize bytes = VkDeviceSize(extent.width) * extent.height * (sheetResolve ? 128 : 48);
      if (!sheetResults || sheetResults->size < bytes) {
        auto next = buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        if (sheetResults)
          retiredBuffers.push_back(std::move(sheetResults));
        sheetResults = std::move(next);
      }
      frame.sheetResults = sheetResults->address;
    }
    const bool psrShadeActive = denoiser && psrCompute && psrShadeCompute && options.rasterPrimary &&
                                options.translucentPsr && !options.accumulate;
    if (psrShadeActive) {
      const VkDeviceSize bytes = 16 + VkDeviceSize(extent.width) * extent.height * 64;
      if (!psrShadeQueue || psrShadeQueue->size < bytes) {
        auto next = buffer(bytes,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           false);
        if (psrShadeQueue)
          retiredBuffers.push_back(std::move(psrShadeQueue));
        psrShadeQueue = std::move(next);
      }
      const uint64_t addr = psrShadeQueue->address;
      std::memcpy(&frame.reliefShell[2], &addr, sizeof(addr));
    }
    configureSparse(command, frame, options, extent);
    configureSheetTiles(frame, options, extent, denoiser != nullptr);
    // Flow's smoke takes the scene's light from the same cells as LIT sprites
    // (flow_volume.glsl flowSceneLight).
    configureVolume(command, frame, options, resources.litOverlays());
    frame.flowLight = 0;
    if (frame.flowConfig[0] && volume.lightAddress) {
      frame.flowLight = volume.lightAddress;
      const uint32_t grid = volume.cellsPerSide | volume.levels << 16;
      std::memcpy(&frame.flowBoxes[0][2][2], &volume.cellUnits, 4);
      std::memcpy(&frame.flowBoxes[0][2][3], &grid, 4);
    }
    beginRayProfile(command, frame);
    beginPathInspector(command, frame);
    frame.config[2] = uint32_t(sequence++);
    // Opt-in diagnostic offset for independently seeded HDR references.
    if (const auto *seed = std::getenv("REMIX_PATH_SAMPLE_SEED"))
      frame.config[2] += uint32_t(std::strtoul(seed, nullptr, 10));
    frame.config[3] = uint32_t(stats.accumulationCount);
    // rtx.native.pathtrace.backdrop: only where nothing else is behind the
    // scene (no dome, no NUMOS sky).
    const bool backdrop = options.backdrop && !(options.sky && (resources.dome().enabled || skyApplied));
    // The meter guide; 2: background pixels (alpha 0 in it) left out.
    frame.firefly[2] = postProcessing->materialGuide() ? (backdrop ? 2.f : 1.f) : 0.f;
    // The radiance that displays as middle grey (0.18) at the current exposure,
    // the automatic part from the meter's latest readback. Set after the scene
    // signature: exposure drifts while the meter adapts.
    const float exposure = options.exposure * (options.autoExposure ? postProcessing->statistics().exposure : 1.f);
    frame.firefly[3] = .18f / std::max(exposure, 1e-12f);
    // The backdrop's radiance: what displays as its colour at this exposure.
    std::array<float, 3> backdropRadiance{};
    if (backdrop) {
      backdropRadiance = displayedRadiance(options.backdropColor, options.prism, options.prismPrimaries == 1,
                                           options.contrast ? options.contrastAmount : 0.f);
      for (float &c : backdropRadiance)
        c /= std::max(exposure, 1e-12f);
    }
    if (options.relativeClamps) {
      frame.firefly[0] *= frame.firefly[3];
      frame.firefly[1] *= frame.firefly[3];
    }
    if (uniform && uniform->host == deviceLocalScene)
      uniform.reset(); // this completed slot's buffer, after a placement switch
    if (deviceLocalScene) {
      if (!uniform)
        uniform = buffer(sizeof(frame), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      const VkBufferCopy copy{.srcOffset = stage(&frame, sizeof(frame)), .size = sizeof(frame)};
      vkCmdCopyBuffer(command, staging.buffer->handle, uniform->handle, 1, &copy);
    } else {
      // (Written by the GPU too: recordVolume swaps the volume fields for LIT sprites' cells.)
      hostBuffer(uniform, &frame, sizeof(frame), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    }
    // The frame constants and the moved lights staged since the table's barrier.
    if (deviceLocalScene)
      barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT);
    stats.samplesPerPixel = options.samples;
    stats.indirectBounces = options.bounces;
    stats.accumulationEnabled = options.accumulate;
    ++stats.accumulationCount;
    stats.sampleSequence = sequence;
    stats.redrawRequested =
        options.accumulate || debugView ||
        (sharc.stats.active && sharc.hasReceivers && sharc.warmFrames < 2 * options.sharcAccumulationFrames);
    lap(breakdown.traceSetupMilliseconds);
    if (textures.empty())
      textures.push_back(resources.sampledMaterial(resources.defaultMaterial(), command));
    breakdown.textureDescriptors += textures.size();
    // The host's paint takes the table's last slot (pathtrace.comp
    // surfacePaint), while the scene's textures leave it free.
    auto paint = std::exchange(surfacePaint, {});
    const bool painting = denoiser && paint.view && paint.draw && textures.size() < PathTracer::textureLimit;
    textures.resize(PathTracer::textureLimit, textures.front());
    if (painting)
      textures.back() = {textures.front().sampler, paint.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo buffers[] = {{table->handle, 0, tableBytes}, {uniform->handle, 0, sizeof(frame)}};
    VkDescriptorImageInfo images[] = {
        {VK_NULL_HANDLE, world->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, transmission->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, sky->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[0]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[1]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[2]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[3]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[4]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[5]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[6]->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, postProcessing->materialGuide() ? postProcessing->materialGuide() : primary[6]->view,
         VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, viewEffects->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, primary[7]->view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSetAccelerationStructureKHR structures[2] = {};
    // Software: the first word of each top level (pathtrace.comp).
    VkDescriptorBufferInfo softwareScenes[2] = {};
    VkWriteDescriptorSet writes[18] = {};
    for (unsigned i = 0; i < 18; ++i) {
      writes[i] = {
          .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1};
      if (i < 2 && software) {
        softwareScenes[i] = {tlas[topCombined ? 2 : i].accel->software->handle, 0, 16};
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &softwareScenes[i];
      } else if (i < 2) {
        structures[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                         .accelerationStructureCount = 1,
                         .pAccelerationStructures = &tlas[topCombined ? 2 : i].accel->handle};
        writes[i].pNext = &structures[i];
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
      } else if (i < 4) {
        writes[i].descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[i].pBufferInfo = &buffers[i - 2];
      } else {
        writes[i].descriptorType =
            i != 6 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = i >= 7 ? &images[i - 5] : i < 6 ? &images[i - 4] : textures.data();
        if (i == 6)
          writes[i].descriptorCount = PathTracer::textureLimit;
      }
    }
    vkUpdateDescriptorSets(device, 18, writes, 0, nullptr);
    if (!imagesInitialized) {
      VkImageMemoryBarrier barriers[2] = {};
      for (unsigned i = 0; i < 2; ++i)
        barriers[i] = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                       .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                       .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                       .image = i ? transmission->handle : world->handle,
                       .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                           nullptr, 0, nullptr, 2, barriers);
      imagesInitialized = true;
    } else
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    lap(breakdown.descriptorMilliseconds);
    VkClearValue clear[2] = {};
    clear[0].color.float32[0] = .025f;
    clear[0].color.float32[1] = .035f;
    clear[0].color.float32[2] = .055f;
    clear[0].color.float32[3] = 1;
    if (backdrop)
      std::copy_n(backdropRadiance.data(), 3, clear[0].color.float32);
    // With a dome, the rasterized sky layer (3D skybox) is drawn over it:
    // alpha -1 marks pixels no sky geometry covered (any draw writes >= 0).
    if (options.sky && (resources.dome().enabled || skyApplied))
      clear[0].color.float32[3] = -1;
    clear[1].depthStencil.depth = 1;
    VkRenderPassBeginInfo skyBegin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                   .renderPass = skyPass,
                                   .framebuffer = skyFramebuffer,
                                   .renderArea = {{0, 0}, extent},
                                   .clearValueCount = 2,
                                   .pClearValues = clear};
    {
      gpu::GpuScope scope(command, "Sky raster", extent);
      vkCmdBeginRenderPass(command, &skyBegin, VK_SUBPASS_CONTENTS_INLINE);
      // The NUMOS sky can take the place of the game's sky geometry.
      if (!skyApplied || skySettings.gameSky != config::SkySettings::GameSky::Hide)
        resources.record(command, true, false, temporalFrame.jitter, extent);
      vkCmdEndRenderPass(command);
    }
    if (timestamps)
      vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, timestamps, 2);
    {
      gpu::GpuScope scope(command, "Light guiding clear");
      beginLightGuiding(command);
      beginSkyGuiding(command);
    }
    auto stageTime = [&](uint32_t query) {
      if (timestamps)
        vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, timestamps, query);
    };
    lap(breakdown.passesMilliseconds);
    pickPrimary = options.lightingScaleDebug != 5;
    recordPrimary(command, options.rasterPrimary);
    lap(breakdown.primaryMilliseconds);
    stageTime(4);
    recordWater(command);
    recordBlood(command, options, resources);
    recordRegir(command);
    recordVolume(command);
    recordSharc(command);
    recordXrEyes(command);
    recordOrca(command, extent);
    recordSparse(command, extent);
    if (denoiser) {
      denoiser->setLocalTuning({options.localAntilagSigma, options.localAntilagSensitivity, options.localHistoryFrames,
                                options.indirectHistoryFrames});
      denoiser->begin(command, temporalFrame, pendingProjection,
                      history.reset() ? pendingProjection : previousProjection, world->view, sky->view,
                      options.localFireflyFilter && (postLocalDenoise || options.bounces > 0));
    }
    stageTime(5);
    // One lighting family (lightingStage): the cache query is gated per
    // frame by sharcConfig, so an idle cache costs no pipeline of its own.
    const auto opaqueSource = denoiser ? temporalCompute : compute;
    VkPipeline opaquePipeline = VK_NULL_HANDLE;
    if (indirectPass.active) {
      opaquePipeline = selectLightingPipeline(opaqueSource, false, true);
      if (!opaquePipeline) {
        indirectPass.active = false;
        // Retry the optional consumer on later frames while it compiles.
        if (indirectPass.results)
          retiredBuffers.push_back(std::move(indirectPass.results));
        std::fprintf(stderr, "Separate indirect consumer unavailable; using inline tracing\n");
      }
    }
    if (!opaquePipeline)
      opaquePipeline = selectLightingPipeline(opaqueSource);
    const auto opaqueKey = selectedLightingKey;
    const auto opaqueFeatures = selectedFeatures;
    const auto opaqueLayout = selectedLayout;
    // The split primary's two launches, in the opaque pipeline's role; until
    // both have compiled, the one launch.
    VkPipeline primaryProducer = VK_NULL_HANDLE, primaryConsumer = VK_NULL_HANDLE;
    uint32_t primaryProducerFeatures = defaultFeatures, primaryConsumerFeatures = defaultFeatures;
    VkPipelineLayout primaryProducerLayout = opaqueLayout, primaryConsumerLayout = opaqueLayout;
    if (frame.primaryLocal && opaquePipeline && !sparse.active) {
      const bool separate = indirectPass.active;
      primaryProducer = selectLightingPipeline(opaqueSource, false, separate, 0, 1);
      primaryProducerFeatures = selectedFeatures;
      primaryProducerLayout = selectedLayout;
      primaryConsumer = selectLightingPipeline(opaqueSource, false, separate, 0, 2);
      primaryConsumerFeatures = selectedFeatures;
      primaryConsumerLayout = selectedLayout;
    }
    const bool primarySplit = primaryProducer && primaryConsumer;
    // The consumer base pipeline without its producer this frame (the pass
    // failed, or its inline variant is still compiling): black indirect light.
    const auto opaqueEntry = lightingPipelines.find(opaqueSource);
    const bool consumerAlone = !indirectPass.active && opaquePipeline == opaqueSource && indirectPass.results &&
                               opaqueEntry != lightingPipelines.end() && opaqueEntry->second.baseSeparateIndirect;
    if (consumerAlone) {
      vkCmdFillBuffer(command, indirectPass.results->handle, 0, VK_WHOLE_SIZE, 0);
      barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    // Sparse rendering launches the opaque pass twice. Both variants compile
    // lazily; until they have, the frame is lit densely.
    VkPipeline sparseLit = VK_NULL_HANDLE, sparseGuides = VK_NULL_HANDLE;
    uint32_t sparseLitFeatures = defaultFeatures, sparseGuidesFeatures = defaultFeatures;
    if (sparse.active && !indirectPass.active) {
      sparseLit = selectLightingPipeline(opaqueSource, false, false, 1);
      sparseLitFeatures = selectedFeatures;
      sparseGuides = selectLightingPipeline(opaqueSource, false, false, 2);
      sparseGuidesFeatures = selectedFeatures;
    }
    sparse.launched = sparseLit && sparseGuides;
    // A changed rate starts Ray Reconstruction's history over, so the image
    // settles at the new rate instead of blending two.
    if (const float rate = sparse.launched ? sparse.rate : 1; rate != sparse.launchedRate) {
      sparse.launchedRate = rate;
      temporalFrame.flags[0] = 1;
    }
    trace::g_sparseState = {options.sparseRendering, sparse.launched, sparse.rate,
                            sparse.launched         ? ""
                            : sparse.inactiveReason ? sparse.inactiveReason
                                                    : "its lighting variants are compiling"};
    VkPipeline indirectPipeline = VK_NULL_HANDLE;
    uint32_t indirectKey = UINT32_MAX;
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, denoiser ? temporalLayout : layout, 0, 1, &set, 0,
                            nullptr);
    if (denoiser) {
      auto inputs = denoiser->inputs();
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 1, 1, &inputs, 0, nullptr);
    }
    // Also with mirrors off: it resolves painted raster pixels once (replaceMirror).
    if (replaces) {
      if (psrShadeActive) {
        barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        const uint32_t header[4] = {0, 0, 0, 1};
        vkCmdUpdateBuffer(command, psrShadeQueue->handle, 0, sizeof(header), header);
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      }
      {
        gpu::GpuScope scope(command, "Primary surface replacement", extent);
        bindTrace(command, psrCompute, temporalLayout, defaultFeatures);
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      }
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                  (psrShadeActive ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : VK_PIPELINE_STAGE_NONE),
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                  (psrShadeActive ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : VK_ACCESS_NONE));
      if (psrShadeActive) {
        gpu::GpuScope shadeScope(command, "PSR reflection shading", extent);
        bindSelected(command, selectLightingPipeline(psrShadeCompute));
        vkCmdDispatchIndirect(command, psrShadeQueue->handle, 4);
        barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      }
    }
    if (denoiser && (temporalFrame.translucency[0] || frame.sparseConfig[2])) {
      gpu::GpuScope scope(command, "Translucency front guides", extent);
      bindTrace(command, frontGuidesCompute, temporalLayout, defaultFeatures);
      vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    // The wavefront kernels' turn over the frame (0), and again for the front
    // sheets' paths (featureSheetRound: before the sheet lighting pass).
    std::function<void(uint32_t)> wavefrontRound;
    if (indirectPass.active) {
      // Scratch is queue-ordered across frame slots. Publish last frame's reads
      // before overwriting, then publish this producer to the opaque consumer.
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
      indirectPipeline = selectLightingPipeline(indirectPass.pipeline);
      indirectKey = selectedLightingKey;
      const auto indirectFeatures = selectedFeatures;
      const auto indirectLayout = selectedLayout;
      // The wavefront kernels (configureWavefront) run as a set or not at all:
      // each reads the records the one before wrote.
      // start, trace, shade, finish, tail, shadow, deferring shade, sky, unpainted shade, unpainted deferring
      // shade; then the arguments kernel
      constexpr size_t lit = 10;
      VkPipeline kernels[lit] = {};
      uint32_t kernelFeatures[lit] = {};
      VkPipelineLayout kernelLayouts[lit] = {};
      const VkPipeline arguments = indirectPass.wavefront[lit];
      bool wavefront = indirectPass.wavefrontActive && arguments && indirectPass.paths;
      for (size_t i = 0; wavefront && i < lit; ++i) {
        kernels[i] = selectLightingPipeline(indirectPass.wavefront[i]);
        kernelFeatures[i] = selectedFeatures;
        kernelLayouts[i] = selectedLayout;
        wavefront = kernels[i] != VK_NULL_HANDLE;
      }
      // The split primary's start kernel (rtx.native.pathtrace.splitPrimary):
      // the pixels with traced surfaces, then the rest without the surface
      // fallbacks; until both have compiled, the one start kernel.
      VkPipeline startTraced = VK_NULL_HANDLE, startRaster = VK_NULL_HANDLE;
      uint32_t startTracedFeatures = defaultFeatures, startRasterFeatures = defaultFeatures;
      VkPipelineLayout startTracedLayout = VK_NULL_HANDLE, startRasterLayout = VK_NULL_HANDLE;
      if (wavefront && options.splitPrimary) {
        startTraced = selectLightingPipeline(indirectPass.wavefront[0], false, false, 0, 1);
        startTracedFeatures = selectedFeatures;
        startTracedLayout = selectedLayout;
        startRaster = selectLightingPipeline(indirectPass.wavefront[0], false, false, 0, 2);
        startRasterFeatures = selectedFeatures;
        startRasterLayout = selectedLayout;
      }
      const bool startSplit = startTraced && startRaster;
      // The local light queue (rtx.native.pathtrace.wavefrontLocalQueue): the
      // deferring shade kernels' queue variants and the local kernel, as a
      // set; until all have compiled, the shade kernels sample themselves.
      VkPipeline localKernel = VK_NULL_HANDLE;
      uint32_t localFeatures = defaultFeatures;
      VkPipelineLayout localLayout = VK_NULL_HANDLE;
      if (wavefront && options.wavefrontShadowQueue && (frame.wavefrontFlags & 2u) && indirectPass.wavefront[11]) {
        constexpr size_t shades[2] = {6, 9};
        VkPipeline queued[2] = {};
        uint32_t queuedFeatures[2] = {};
        VkPipelineLayout queuedLayouts[2] = {};
        bool ready = true;
        for (size_t i = 0; i < 2; ++i) {
          queued[i] = selectLightingPipeline(indirectPass.wavefront[shades[i]], false, false, 0, 0, 1);
          queuedFeatures[i] = selectedFeatures;
          queuedLayouts[i] = selectedLayout;
          ready = ready && queued[i] != VK_NULL_HANDLE;
        }
        const VkPipeline local = selectLightingPipeline(indirectPass.wavefront[11]);
        if (ready && local) {
          localKernel = local;
          localFeatures = selectedFeatures;
          localLayout = selectedLayout;
          for (size_t i = 0; i < 2; ++i) {
            kernels[shades[i]] = queued[i];
            kernelFeatures[shades[i]] = queuedFeatures[i];
            kernelLayouts[shades[i]] = queuedLayouts[i];
          }
        }
      }
      // The paint peel queue (rtx.native.pathtrace.wavefrontPeelQueue): the
      // painted shade kernel's queue variant (with the local light queue's
      // when that runs) and the peel kernel; until both have compiled, the
      // painted shade kernel peels.
      VkPipeline peelKernel = VK_NULL_HANDLE;
      uint32_t peelFeatures = defaultFeatures;
      VkPipelineLayout peelLayout = VK_NULL_HANDLE;
      if (wavefront && options.wavefrontPeelQueue && (frame.wavefrontFlags & 4u) && indirectPass.wavefront[12]) {
        const size_t painted = options.wavefrontShadowQueue ? 6 : 2;
        const VkPipeline shade =
            selectLightingPipeline(indirectPass.wavefront[painted], false, false, 0, 0, (localKernel ? 1u : 0u) | 2u);
        const uint32_t shadeFeatures = selectedFeatures;
        const VkPipelineLayout shadeLayout = selectedLayout;
        const VkPipeline peel = selectLightingPipeline(indirectPass.wavefront[12]);
        if (shade && peel) {
          peelKernel = peel;
          peelFeatures = selectedFeatures;
          peelLayout = selectedLayout;
          kernels[painted] = shade;
          kernelFeatures[painted] = shadeFeatures;
          kernelLayouts[painted] = shadeLayout;
        }
      }
      if (wavefront) {
        wavefrontRound = [=, this](uint32_t sheets) {
          constexpr auto computeWrite = VK_ACCESS_SHADER_WRITE_BIT;
          constexpr auto computeAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
          constexpr auto indirect = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
          const VkDeviceSize pixels = VkDeviceSize(extent.width) * extent.height;
          const VkDeviceSize header = pixels * IndirectPass::wavefrontPlanes * 16;
          const VkBuffer paths = indirectPass.paths->handle;
          const uint32_t screenX = (extent.width + 7) / 8, screenY = (extent.height + 7) / 8;
          // The queue's counters start at zero (last frame's kernels done with them).
          barrier(command, compute | indirect, computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
          vkCmdFillBuffer(command, paths, header, IndirectPass::wavefrontQueueHeader, 0);
          barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, compute, computeAccess);
          // (The sheets' start and finish: over the sheet tiles, as the sheet
          // lighting pass; the lean start alone, a front sheet being the
          // G-buffer's.)
          const auto overScreen = [=, this] {
            if (sheets && sheetTiles.active)
              vkCmdDispatchIndirect(command, sheetTiles.buffer->handle, 0);
            else
              vkCmdDispatch(command, screenX, screenY, 1);
          };
          if (startSplit && !sheets) {
            {
              gpu::GpuScope scope(command, "Trace indirect (wavefront start, traced surfaces)", extent);
              bindTrace(command, startTraced, startTracedLayout, startTracedFeatures);
              vkCmdDispatch(command, screenX, screenY, 1);
            }
            barrier(command, compute, computeWrite, compute, computeAccess);
            gpu::GpuScope scope(command, "Trace indirect (wavefront start)", extent);
            bindTrace(command, startRaster, startRasterLayout, startRasterFeatures);
            vkCmdDispatch(command, screenX, screenY, 1);
          } else if (startSplit) {
            // (A measured sheet's start traces its camera ray for the sheet's
            // optics: with such materials in the scene, the start that has one.)
            gpu::GpuScope scope(command, "Sheet paths (wavefront start)", extent);
            if (frame.sheetMaterials)
              bindTrace(command, startTraced, startTracedLayout, startTracedFeatures | sheets);
            else
              bindTrace(command, startRaster, startRasterLayout, startRasterFeatures | sheets);
            overScreen();
          } else {
            gpu::GpuScope scope(command, sheets ? "Sheet paths (wavefront start)" : "Trace indirect (wavefront start)",
                                extent);
            bindTrace(command, kernels[0], kernelLayouts[0], kernelFeatures[0] | sheets);
            overScreen();
          }
          // The start's sky rays: their arguments (pushed bit 31), then the sky
          // kernel over the paths that have them.
          barrier(command, compute, computeWrite, compute, computeAccess);
          bindTrace(command, arguments, temporalLayout, 0x80000000u);
          vkCmdDispatch(command, 1, 1, 1);
          barrier(command, compute, computeWrite, compute | indirect,
                  computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
          {
            gpu::GpuScope scope(command, sheets ? "Sheet paths (wavefront sky)" : "Trace indirect (wavefront sky)",
                                extent);
            bindTrace(command, kernels[7], kernelLayouts[7], kernelFeatures[7] | sheets);
            vkCmdDispatchIndirect(command, paths, header + 144 * 4);
          }
          // Each split bounce over the paths the one before left going: its
          // arguments, the shadow rays of the bounce before, its rays'
          // receivers, its shading (dispatches of no groups once every path has
          // ended). Then the tail: the remaining bounces of the few paths left,
          // in one kernel (each bounce's own kernels cost more in launches and
          // barriers than its paths do), also after the last bounce: a shade
          // kernel leaves the layer after a blended one to the next kernels.
          const uint32_t bounces = std::min(options.bounces, IndirectPass::wavefrontMaxBounces);
          // A blended layer passed is a turn of the kernels and no bounce: with
          // such geometry one turn more may be split, or at `bounces` turns the
          // paths that met a layer are all still going and the tail's (bounces
          // 1, water over the screen at 285x160: every pixel's path, 1.4 ms).
          const uint32_t split =
              std::clamp(options.wavefrontBounces, 1u,
                         std::min(bounces + (hasBlendedGeometry ? 1u : 0u), IndirectPass::wavefrontMaxBounces));
          for (uint32_t bounce = 0;; ++bounce) {
            barrier(command, compute, computeWrite, compute, computeAccess);
            bindTrace(command, arguments, temporalLayout, defaultFeatures);
            vkCmdDispatch(command, 1, 1, 1);
            barrier(command, compute, computeWrite, compute | indirect,
                    computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            const uint32_t argument = std::min(bounce, IndirectPass::wavefrontMaxBounces - 1);
            const VkDeviceSize slot = header + (8 + 4 * argument) * 4, shadowSlot = header + (80 + 4 * argument) * 4;
            if (bounce && localKernel) {
              // The vertices' local light samples, into their shadow items.
              {
                gpu::GpuScope scope(command,
                                    sheets ? "Sheet paths (wavefront local lights)"
                                           : "Trace indirect (wavefront local lights)",
                                    extent);
                bindTrace(command, localKernel, localLayout, localFeatures);
                vkCmdDispatchIndirect(command, paths, shadowSlot);
              }
              barrier(command, compute, computeWrite, compute | indirect,
                      computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            }
            if (bounce && options.wavefrontShadowQueue) {
              gpu::GpuScope scope(
                  command, sheets ? "Sheet paths (wavefront shadow)" : "Trace indirect (wavefront shadow)", extent);
              bindTrace(command, kernels[5], kernelLayouts[5], kernelFeatures[5]);
              vkCmdDispatchIndirect(command, paths, shadowSlot);
            }
            if (bounce == split) {
              barrier(command, compute, computeWrite, compute, computeAccess);
              gpu::GpuScope scope(command, sheets ? "Sheet paths (wavefront tail)" : "Trace indirect (wavefront tail)",
                                  extent);
              bindTrace(command, kernels[4], kernelLayouts[4], kernelFeatures[4]);
              vkCmdDispatchIndirect(command, paths, slot);
              break;
            }
            barrier(command, compute, computeWrite, compute, computeAccess);
            {
              gpu::GpuScope scope(
                  command, sheets ? "Sheet paths (wavefront trace)" : "Trace indirect (wavefront trace)", extent);
              bindTrace(command, kernels[1], kernelLayouts[1], kernelFeatures[1]);
              vkCmdDispatchIndirect(command, paths, slot);
            }
            // The trace kernel sorted the paths: those with paint before the
            // receiver to the painted list (its dispatch at word 152), the rest
            // for the shade kernel without the paint peel. The two write
            // different paths.
            barrier(command, compute, computeWrite, compute | indirect,
                    computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            if (peelKernel) {
              // The painted paths' paint, for the painted shade kernel.
              {
                gpu::GpuScope scope(
                    command, sheets ? "Sheet paths (wavefront paint peel)" : "Trace indirect (wavefront paint peel)",
                    extent);
                bindTrace(command, peelKernel, peelLayout, peelFeatures);
                vkCmdDispatchIndirect(command, paths, header + 152 * 4);
              }
              barrier(command, compute, computeWrite, compute | indirect,
                      computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
            }
            {
              gpu::GpuScope scope(command,
                                  sheets ? "Sheet paths (wavefront shade unpainted)"
                                         : "Trace indirect (wavefront shade unpainted)",
                                  extent);
              const size_t shade = options.wavefrontShadowQueue ? 9 : 8;
              bindTrace(command, kernels[shade], kernelLayouts[shade], kernelFeatures[shade]);
              vkCmdDispatchIndirect(command, paths, slot);
            }
            {
              gpu::GpuScope scope(command,
                                  sheets ? "Sheet paths (wavefront shade painted)"
                                         : "Trace indirect (wavefront shade painted)",
                                  extent);
              const size_t shade = options.wavefrontShadowQueue ? 6 : 2;
              bindTrace(command, kernels[shade], kernelLayouts[shade], kernelFeatures[shade]);
              vkCmdDispatchIndirect(command, paths, header + 152 * 4);
            }
          }
          barrier(command, compute, computeWrite, compute, computeAccess);
          {
            gpu::GpuScope scope(
                command, sheets ? "Sheet paths (wavefront finish)" : "Trace indirect (wavefront finish)", extent);
            bindTrace(command, kernels[3], kernelLayouts[3], kernelFeatures[3] | sheets);
            overScreen();
          }
        };
        wavefrontRound(0);
      } else if (indirectPass.fastActive && indirectPass.fastPipeline && indirectPass.fallback &&
                 frame.target[3] != 0 && options.samples == 1 && options.bounces > 0 && !orca.active) {
        constexpr auto compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        constexpr auto indirectStage = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        constexpr auto computeAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        const VkPipeline fastPipe =
            rayProfile.path ? selectLightingPipeline(indirectPass.fastPipeline) : indirectPass.fastPipeline;
        const uint32_t fastFeatures =
            (decalMaterialsActive ? featureDecals : 0u) | (!hasBlendedGeometry ? (1u << 17) : 0u);
        barrier(command, compute | indirectStage, computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdFillBuffer(command, indirectPass.fallback->handle, 0, 16, 0);
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, compute, computeAccess);
        {
          gpu::GpuScope scope(command, "Trace indirect (SHARC fast path)", extent);
          bindTrace(command, fastPipe, temporalLayout, fastFeatures);
          vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        }
        barrier(command, compute, VK_ACCESS_SHADER_WRITE_BIT, compute | indirectStage,
                computeAccess | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
        {
          gpu::GpuScope scope(command, "Trace indirect (fallback, SHARC query)", extent);
          bindTrace(command, indirectPipeline, indirectLayout, indirectFeatures | (1u << 16));
          vkCmdDispatchIndirect(command, indirectPass.fallback->handle, 0);
        }
      } else {
        gpu::GpuScope scope(
            command, querySharc ? "Trace indirect (separate pass, SHARC query)" : "Trace indirect (separate pass)",
            extent);
        bindTrace(command, indirectPipeline, indirectLayout, indirectFeatures);
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      }
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    {
      // One dispatch: surface shading, sun and local-light shadow rays,
      // emissive sampling, water and (unless separate) the indirect path.
      const char *name = indirectPass.active ? "Trace opaque: direct, sun, local, emissive"
                         : querySharc        ? "Trace opaque: direct, sun, local, emissive, indirect+SHARC"
                                             : "Trace opaque: direct, sun, local, emissive, indirect";
      if (sparse.launched) {
        // The two launches write disjoint pixels.
        {
          gpu::GpuScope scope(command, "Sparse rendering: guides of unlit pixels", extent);
          bindTrace(command, sparseGuides, opaqueLayout, sparseGuidesFeatures);
          vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        }
        gpu::GpuScope scope(command,
                            querySharc ? "Trace opaque, selected pixels: direct, sun, local, emissive, indirect+SHARC"
                                       : "Trace opaque, selected pixels: direct, sun, local, emissive, indirect",
                            extent);
        bindTrace(command, sparseLit, opaqueLayout, sparseLitFeatures);
        vkCmdDispatchIndirect(command, sparse.count->handle, 16);
      } else if (primarySplit) {
        // The split primary: surfaces and local light, listing the pixels
        // with traced surfaces; those whole (the one launch's pipeline over
        // the list), then the rest from the producer's results.
        const VkDeviceSize listOffset = VkDeviceSize(extent.width) * extent.height * 48;
        const uint32_t listArguments[4] = {0, 0, 1, 0};
        vkCmdUpdateBuffer(command, primaryLocal->handle, listOffset, sizeof(listArguments), listArguments);
        barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        {
          gpu::GpuScope scope(command, "Trace opaque: primary surface, local (split primary)", extent);
          bindTrace(command, primaryProducer, primaryProducerLayout, primaryProducerFeatures);
          vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        }
        barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
        {
          // Disjoint from the consumer's pixels.
          gpu::GpuScope scope(command, "Trace opaque: traced primary surfaces (split primary)", extent);
          bindTrace(command, opaquePipeline, opaqueLayout, opaqueFeatures | featurePrimaryList);
          vkCmdDispatchIndirect(command, primaryLocal->handle, listOffset);
        }
        gpu::GpuScope scope(command, "Trace opaque: direct, sun, emissive (split primary)", extent);
        bindTrace(command, primaryConsumer, primaryConsumerLayout, primaryConsumerFeatures);
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      } else {
        gpu::GpuScope scope(command, name, extent);
        bindTrace(command, opaquePipeline, opaqueLayout, opaqueFeatures);
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      }
    }
    stageTime(6);
    // Publish opaque lighting, RNG and sheet count to transparent composition.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    if (restir.active) {
      recordRestir(command, extent);
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    } else if (splitLightingActive && denoiser && postSplit) {
      gpu::GpuScope scope(command, "Trace split local/emissive direct", extent);
      bindSelected(command, selectLightingPipeline(splitDirectCompute, options.separateLocalLighting == 3));
      vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    stageTime(7);
    stageTime(10);
    if (denoiser) {
      denoiser->beginConfidence(command);
      if (postReblur) {
        barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        const auto confidence = selectLightingPipeline(confidenceCompute);
        bindTrace(command, confidence, selectedLayout,
                  selectedFeatures | (indirectPass.active ? featureIndirectSequence : 0u));
        gpu::GpuScope scope(command, "Trace indirect confidence (1/5 res)", (extent.width + 4) / 5,
                            (extent.height + 4) / 5);
        vkCmdDispatch(command, ((extent.width + 4) / 5 + 7) / 8, ((extent.height + 4) / 5 + 7) / 8, 1);
      }
      stageTime(8);
      denoiser->recordOpaque(command);
      // NRD binds its own sets and layout. Restore both tracer sets before
      // reading the opaque result or writing foreground signals.
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 0, 1, &set, 0, nullptr);
      auto inputs = denoiser->inputs();
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 1, 1, &inputs, 0, nullptr);
    } else {
      stageTime(8);
    }
    stageTime(11);
    // The host's paint on the opaque surfaces, lit by now and composed below:
    // their depth is still in the guide, which the front sheets' replaces.
    bool painted = false;
    if (painting) {
      gpu::GpuScope scope(command, "Surface paint (host passes)", extent);
      painted = paint.draw(command, denoiser->image(denoise::Depth).view, temporalFrame.jitter);
    }
    surfacePainted = painted;
    // The multi-sheet pass compiles off the activation batch; until it is
    // ready the composition pass composes layered pixels from the front
    // sheet's light (REMIX_MULTI_SHEET_FALLBACK=1 keeps it so, for comparison).
    // With layer reuse that is the multi-sheet pass's own result (deeper
    // layers take the front one's light) at a fraction of its cost: the sheet
    // lighting and composition passes are smaller stages (a screen of
    // two-layer glass at 1129x635 on an RTX 2080: 18.8 ms -> 3.4 + 1.8 ms).
    static const bool fallbackRequested = [] {
      const auto *value = std::getenv("REMIX_MULTI_SHEET_FALLBACK");
      return value && std::strcmp(value, "1") == 0;
    }();
    const bool forceFallback = fallbackRequested || options.layerReuse;
    if (denoiser && !temporalTransparencyCompute && !multiSheetFailed && !forceFallback) {
      try {
        createLightingPipelines(
            {{lightingStage(trace::Stage::temporalTransparency), temporalLayout, &temporalTransparencyCompute, false}});
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        if (error != VK_NOT_READY) {
          multiSheetFailed = true;
          std::fprintf(stderr, "Multi-sheet pass unavailable (%d); composing layered pixels from the front sheet\n",
                       int(error));
        }
      }
    }
    const auto multiSheetPipeline = forceFallback ? VK_NULL_HANDLE
                                    : denoiser    ? temporalTransparencyCompute
                                                  : transparencyCompute;
    // The camera's media (the traced medium, or raster fog and its glow, and
    // light shafts) in front of every pixel's first surface that is not a
    // sheet, in a stage of their own: inlined in the composition stages they
    // ran at the occupancy of the sheets' code (glass filling the screen:
    // 8.1 ms of single-sheet composition, 3 ms without the media) and cost
    // the plain tiles most of theirs. The composition stages read the result
    // (featureCameraFogPass); without a medium they compose none.
    const bool rasterFog = frame.volumeConfig[0] == 0 && frame.volumeConfig[1] == 1;
    const bool media = (frame.volumeConfig[0] & 1) || rasterFog || frame.volumeShaftConfig[0] || frame.flowConfig[0];
    // (It compiles with the raw or the temporal lighting passes; never a frame
    // without the media for want of it.)
    // With the denoiser the variant that reads what a mirror, glass, a portal
    // or a screen shows, as the composition does: both take the same distance.
    VkPipeline &fogCompute = denoiser ? cameraFogTemporalCompute : cameraFogCompute;
    const VkPipelineLayout fogLayout = denoiser ? temporalLayout : layout;
    if (media && !fogCompute)
      awaitLightingPipelines({{denoiser ? trace::Stage::cameraFogTemporal : trace::Stage::cameraFog, fogLayout,
                               &fogCompute, false, false, false, false}});
    const bool cameraFog = media && fogCompute;
    // The scattered light at half resolution: a sample of each 2x2 block
    // (rtx.native.pathtrace.volumetricHalfResolution). Not while there is fire
    // or smoke to see (but in a traced medium, whose march costs far more):
    // unlike fog's, their detail is at the pixel, and what the upscaler gets
    // is a fraction of the screen's already.
    const bool fogHalf = options.volumetricHalfResolution && (!frame.flowConfig[0] || (frame.volumeConfig[0] & 1));
    const uint32_t fogFeatures = cameraFog ? featureCameraFogPass | (fogHalf ? featureCameraFogHalf : 0u) : 0u;
    // The overlays drawn after the frame, behind its smoke (raster.frag).
    overlay.smoke = VK_NULL_HANDLE;
    if (cameraFog && frame.flowConfig[0]) {
      overlay.smoke = sheetResults->handle;
      overlay.smokeFirst = extent.width * extent.height;
      overlay.smokeExtent[0] = fogHalf ? (extent.width + 1) / 2 : extent.width;
      overlay.smokeExtent[1] = fogHalf ? (extent.height + 1) / 2 : extent.height;
    }
    if (cameraFog) {
      const VkExtent2D fogExtent = fogHalf ? VkExtent2D{(extent.width + 1) / 2, (extent.height + 1) / 2} : extent;
      gpu::GpuScope scope(command, "Camera fog (volumetrics)", fogExtent);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, fogLayout, 0, 1, &set, 0, nullptr);
      if (denoiser) {
        auto inputs = denoiser->inputs();
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, fogLayout, 1, 1, &inputs, 0, nullptr);
      }
      bindTrace(command, fogCompute, fogLayout, defaultFeatures | fogFeatures);
      vkCmdDispatch(command, (fogExtent.width + 7) / 8, (fogExtent.height + 7) / 8, 1);
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                  (overlay.smoke ? VkPipelineStageFlags(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) : 0u),
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    // Sheet tiles (sheet_tiles.cpp): the sheet passes launch over the tiles
    // with a sheet, the plain composition over the rest.
    const bool tiled = sheetTiles.active;
    if (tiled)
      recordSheetTiles(command, extent);
    if (tiled || cameraFog) {
      // (Both bind the tracer's set with the base layout.)
      if (denoiser) {
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 0, 1, &set, 0, nullptr);
        auto inputs = denoiser->inputs();
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 1, 1, &inputs, 0, nullptr);
      }
    }
    const auto launchSheets = [&](VkDeviceSize dispatch) {
      if (tiled)
        vkCmdDispatchIndirect(command, sheetTiles.buffer->handle, dispatch);
      else
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
    };
    // The front sheets' paths through the wavefront kernels (sheetRound in
    // pathtrace.comp), for the sheet lighting pass: its own steps' loop is
    // several times their time for the same paths. The opaque pass has read
    // the frame's own turn (IndirectResults); nothing after this reads the
    // paths' planes.
    const bool sheetPaths = options.sheetPathQueue && wavefrontRound && denoiser && options.rasterPrimary &&
                            hasBlendedGeometry && !debugView;
    if (sheetPaths) {
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 0, 1, &set, 0, nullptr);
      auto inputs = denoiser->inputs();
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, temporalLayout, 1, 1, &inputs, 0, nullptr);
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
      wavefrontRound(featureSheetRound | (!multiSheetPipeline ? featureMultiSheetFallback : 0u));
      barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    {
      // The front sheet's light (direct, paths, reused GI), for the
      // composition below; this frame's opaque radiance and NRD outputs are
      // available to its reuse. Layered pixels take it only when the
      // composition pass composes them (the multi-sheet pass lights its own
      // front sheet).
      const auto sheetSource = denoiser ? sheetTemporalCompute : sheetCompute;
      const uint32_t sheetFeatures =
          (!multiSheetPipeline ? featureMultiSheetFallback : 0u) | (sheetPaths ? featureSheetRound : 0u);
      // Two launches (pathtrace.comp primaryRole in the sheet lighting
      // kernel): the sheets whose path is traced here, then the others
      // without the path's code. Both variants compiled; else the one launch.
      VkPipeline sheetPathed = VK_NULL_HANDLE, sheetLean = VK_NULL_HANDLE;
      uint32_t sheetPathedFeatures = defaultFeatures, sheetLeanFeatures = defaultFeatures;
      VkPipelineLayout sheetPathedLayout = layout, sheetLeanLayout = layout;
      if (options.splitPrimary) {
        sheetPathed = selectLightingPipeline(sheetSource, false, false, 0, 1);
        sheetPathedFeatures = selectedFeatures | sheetFeatures;
        sheetPathedLayout = selectedLayout;
        sheetLean = selectLightingPipeline(sheetSource, false, false, 0, 2);
        sheetLeanFeatures = selectedFeatures | sheetFeatures;
        sheetLeanLayout = selectedLayout;
      }
      if (sheetPathed && sheetLean && sheetPathed != sheetSource && sheetLean != sheetSource &&
          sheetPathed != sheetLean) {
        // The path launch first: each launch tells the sheet round's paths
        // from the pixel's record, which the other launch's result would
        // replace (the lean launch's results read back as no path queued,
        // and the path launch traced every one of them again: sheet lighting
        // 4.8 ms to 8.4 ms). A record the path launch wrote reads as its own
        // pixel's to the lean one either way.
        {
          gpu::GpuScope scope(command, "Sheet lighting (front sheet, paths)", extent);
          bindTrace(command, sheetPathed, sheetPathedLayout, sheetPathedFeatures);
          launchSheets(0);
        }
        gpu::GpuScope scope(command, "Sheet lighting (front sheet, no path here)", extent);
        bindTrace(command, sheetLean, sheetLeanLayout, sheetLeanFeatures);
        launchSheets(0);
      } else {
        gpu::GpuScope scope(command, "Sheet lighting (front sheet)", extent);
        const auto sheetPipeline = selectLightingPipeline(sheetSource);
        selectedFeatures |= sheetFeatures;
        bindSelected(command, sheetPipeline);
        launchSheets(0);
      }
    }
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    const auto singleTransparencyPipeline =
        selectLightingPipeline(denoiser ? singleTemporalTransparencyCompute : singleTransparencyCompute);
    if (!multiSheetPipeline)
      selectedFeatures |= featureMultiSheetFallback;
    const uint32_t composeFeatures = fogFeatures | (painted ? featureSurfacePaint : 0u);
    selectedFeatures |= composeFeatures; // (the plain tiles' too)
    if (tiled) {
      // The sheet tiles' pixels with one sheet: the front composition, a
      // fraction of the single-sheet stage, whose layers' walk and lighting
      // (the multi-sheet fallback's, inlined paths and all) set its registers
      // for every pixel. The layered tiles' layered pixels: the single-sheet
      // stage (layeredComposition), while it composes them.
      {
        gpu::GpuScope scope(command, "Trace transparency (single sheet)", extent);
        bindTrace(command, frontComposition(denoiser != nullptr), selectedLayout, selectedFeatures);
        launchSheets(0);
      }
      if (!multiSheetPipeline) {
        gpu::GpuScope scope(command, "Trace transparency (layered fallback)", extent);
        bindTrace(command, singleTransparencyPipeline, selectedLayout, selectedFeatures | featureLayeredComposition);
        launchSheets(32);
      }
    } else {
      gpu::GpuScope scope(command, "Trace transparency (single sheet)", extent);
      bindSelected(command, singleTransparencyPipeline);
      launchSheets(0);
    }
    if (tiled) {
      // The tiles without a sheet (disjoint from the launch above).
      gpu::GpuScope scope(command, "Trace transparency (plain tiles)", extent);
      bindTrace(command, plainComposition(denoiser != nullptr), selectedLayout, selectedFeatures);
      launchSheets(16);
    }
    // Single-sheet composition replaces its scratch count with stable depth (0..1).
    // The batch shader only visits counts > 1, so these pixels remain untouched.
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    const auto transparencyPipeline = multiSheetPipeline ? selectLightingPipeline(multiSheetPipeline) : VK_NULL_HANDLE;
    const auto transparencyKey = selectedLightingKey;
    if (transparencyPipeline) {
      gpu::GpuScope scope(command, "Trace transparency (multi-sheet)", extent);
      selectedFeatures |= composeFeatures;
      bindSelected(command, transparencyPipeline);
      launchSheets(0);
    }
    if (prewarmPending) {
      // Behind this frame's own requests: those get the workers first.
      prewarmPending = false;
      prewarmQueue.clear();
      for (auto &[source, entry] : lightingPipelines)
        if (entry.variants)
          prewarmQueue.push_back(source);
    }
    // A request costs this thread time (a shader module, a key), and a scene
    // asks for some 25 at once: one source at least and about 2 ms a frame.
    // Nothing waits for them; what a frame needs it has asked for above.
    for (const auto start = std::chrono::steady_clock::now(); !prewarmQueue.empty();) {
      const auto entry = lightingPipelines.find(prewarmQueue.back());
      prewarmQueue.pop_back();
      if (entry != lightingPipelines.end())
        prewarmLightingVariants(entry->second);
      if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(2))
        break;
    }
    if (prewarmConfigurationsPending && denoiser) {
      prewarmConfigurationsPending = false;
      prewarmTemporalConfigurations(indirectPlanned(options));
    }
    if (timestamps) {
      vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, timestamps, 3);
      timingPending = true;
    }
#if REMIX_HAS_NUMOS
    if (skyActive)
      guardSky([&] {
        gpu::GpuScope scope(command, "NUMOS screen clouds");
        const auto depth = denoiser ? denoiser->image(denoise::OpaqueDepth) : upscale::Input{};
        numosSky->recordPostDepth(command, depth.image, depth.view);
      });
#endif
    if (denoiser)
      denoiser->record(command);
#if REMIX_HAS_NUMOS
    // Over: the game's sky stays in place of NUMOS's.
    skyComposited = skyActive && denoiser && skySettings.gameSky != config::SkySettings::GameSky::Over;
    if (skyActive && denoiser)
      guardSky([&] {
        gpu::GpuScope scope(command, "NUMOS composite", extent);
        const auto color = denoiser->image(denoise::Composed), depth = denoiser->image(denoise::OpaqueDepth);
        const auto transmittance = denoiser->image(denoise::Transmission),
                   background = denoiser->image(denoise::Direct);
        numosSky->recordComposite(command, color.image, color.view, depth.image, depth.view,
                                  numosSky->environmentScale() * skySettings.radianceScale, skySettings.gameSky,
                                  {transmittance.image, transmittance.view, background.image, background.view,
                                   primary[0]->handle, primary[0]->view});
      });
#endif
    stageTime(9);
    if (stateProfile) {
      const uint64_t values[] = {frame.config[2],
                                 frameIndex,
                                 uint64_t(querySharc),
                                 uint64_t(deviceLocalScene),
                                 uint64_t(indirectPass.active),
                                 uint64_t(opaquePipeline),
                                 opaqueKey,
                                 uint64_t(indirectPipeline),
                                 indirectKey,
                                 uint64_t(transparencyPipeline),
                                 transparencyKey,
                                 tlas[0].accel ? tlas[0].accel->address : 0,
                                 tlas[1].accel ? tlas[1].accel->address : 0,
                                 table->address,
                                 uint64_t(table->memory),
                                 table->size,
                                 uniform->address,
                                 uint64_t(uniform->memory),
                                 frame.lightNodes,
                                 frame.lightEmitters,
                                 frame.sharcHash,
                                 frame.sharcAccumulation,
                                 frame.sharcResolved,
                                 frame.indirectResults,
                                 stats.sceneGeneration,
                                 stats.staticTlasBuilds,
                                 hashBytes(tailData, tableBytes - prefixBytes, hashBytes(prefixData, prefixBytes))};
      traceState.clear();
      for (auto value : values) {
        traceState += std::to_string(value);
        traceState += ',';
      }
      constexpr char hex[] = "0123456789abcdef";
      for (size_t i = 0; i < sizeof(frame); ++i) {
        const auto value = reinterpret_cast<const uint8_t *>(&frame)[i];
        traceState += hex[value >> 4];
        traceState += hex[value & 15];
      }
    }
    frameGeneration = {};
    if (upscaler) {
      // Lit below the geometry's resolution: the upscaler first brings the
      // frame to the geometry's size (TraceOptions::lightingScale).
      const bool scaled = geometryFramebuffer && options.rasterPrimary;
      upscale::LightingGuides lit;
      if (scaled) {
        auto guide = [](const std::unique_ptr<Image> &image) { return upscale::Input{image->handle, image->view}; };
        lit = {.lowPosition = guide(primary[0]),
               .lowNormal = guide(primary[1]),
               .lowAlbedo = guide(primary[2]),
               .position = guide(geometry[0]),
               .normal = guide(geometry[1]),
               .albedo = guide(geometry[2]),
               .previous = guide(geometry[3]),
               .camera = frame.camera,
               .previousCamera = temporalFrame.previousCamera,
               .jitter = {temporalFrame.jitter[0], temporalFrame.jitter[1]},
               .debug = options.lightingScaleDebug,
               .frames = options.lightingScaleFrames};
      }
      upscaler->record(command, denoiser->image(denoise::Composed), denoiser->image(denoise::Depth),
                       denoiser->image(denoise::Motion), denoiser->image(denoise::Transmission), pendingProjection,
                       scaled ? geometryJitter : temporalFrame.jitter, temporalFrame.timing[0], options.fsrSharpness,
                       temporalFrame.flags[0],
                       {denoiser->image(denoise::RrDiffuse), denoiser->image(denoise::RrSpecular),
                        denoiser->image(denoise::RrNormal), denoiser->image(denoise::RrHitDistance)},
                       resources.view(), scaled ? &lit : nullptr);
      // Frame generation (runtime/frame_generation.h) interpolates the
      // finished frame with the depth and motion the upscaler just prepared.
      frameGeneration.images = upscaler->frameGenerationInputs();
      frameGeneration.view = resources.view();
      frameGeneration.projection = pendingProjection;
      frameGeneration.previousView = history.reset() ? resources.view() : previousView;
      frameGeneration.previousProjection = history.reset() ? pendingProjection : previousProjection;
      frameGeneration.frameMilliseconds = temporalFrame.timing[0];
      frameGeneration.reset = temporalFrame.flags[0] != 0;
      frameGeneration.valid = frameGeneration.images.valid && !debugView;
    }
    captureLinear(command);
    if (debugView == sceneAgainstRasterView) {
      if (!sceneAgainstRasterCompute)
        awaitLightingPipelines(
            {{trace::Stage::sceneAgainstRaster, layout, &sceneAgainstRasterCompute, false, false, false, false}});
      if (sceneAgainstRasterCompute) {
        gpu::GpuScope scope(command, "Debug view: traced scene against raster", extent);
        barrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        bindTrace(command, sceneAgainstRasterCompute, layout, defaultFeatures);
        vkCmdDispatch(command, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
      }
    }
    finishPbrReuse(command);
    finishRayProfile(command);
    finishPathInspector(command);
    finishLightGuiding(command);
    finishSharc(command);
    rendered = true;
    barrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    stats.accelerationBytes = 0;
    for (const auto &arena : arenas)
      stats.accelerationBytes += arena->buffer->size;
    if (scratch)
      stats.accelerationBytes += scratch->size;
    if (topScratch)
      stats.accelerationBytes += topScratch->size;
    for (const auto &top : tlas)
      if (top.instances)
        stats.accelerationBytes += top.instances->size;
    stats.peakAccelerationBytes = std::max(stats.accelerationBytes, stats.peakAccelerationBytes);
  }

  // REMIX_ACCEL_PROFILE=<file>: a CSV row per recorded frame with its
  // acceleration structure work (wall-clock time, so other recordings can be
  // lined up with it). The GPU build time is the last one read back, a few
  // frames behind the others.
  void PathTracer::Gpu::profileAcceleration() {
    static FILE *file = [] {
      const char *path = std::getenv("REMIX_ACCEL_PROFILE");
      FILE *out = path && *path ? std::fopen(path, "a") : nullptr;
      if (out && std::ftell(out) == 0)
        std::fprintf(out, "time_ms,geometry_ms,conversions,bottom_ms,top_ms,blas_builds,blas_refits,built_triangles,"
                          "refit_triangles,structures_created,top_update,top_instances,gpu_build_ms\n");
      return out;
    }();
    if (!file)
      return;
    const auto &a = trace::g_accelNow;
    const auto now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    std::fprintf(file, "%lld,%.3f,%llu,%.3f,%.3f,%u,%u,%llu,%llu,%u,%d,%u,%.3f\n", static_cast<long long>(now),
                 tickMilliseconds(geometryTicks), static_cast<unsigned long long>(performance.geometryConversions),
                 a.bottom, a.top, a.bottomBuilds - a.bottomRefits, a.bottomRefits,
                 static_cast<unsigned long long>(a.builtTriangles), static_cast<unsigned long long>(a.refitTriangles),
                 a.created, int(a.update), a.topInstances, double(stats.gpuBuildMilliseconds));
    std::fflush(file);
  }

  scene::TraceFrame PathTracer::prepareScene(RasterRenderer &resources, const TraceOptions &options) const {
    using Clock = std::chrono::steady_clock;
    auto &g = *m_gpu;
    const char *profile = std::getenv("REMIX_OPACITY_PROFILE");
    const auto start = Clock::now();
    if (!g.workers)
      g.workers = std::make_unique<WorkerPool>();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g.epoch).count();
    const bool filterEmission = options.emissiveLights && options.localLights &&
                                (options.freezeEmissiveRadiance || options.stabilizeEmissiveLighting);
    // The persistent static set stays in the tracer's units (updated from the
    // handles that changed); the frame's other draws are prepared as before:
    // coverage proof is CPU-only and can overlap the previous GPU submission,
    // and cached partitions are found on workers, the rest proved in draw
    // order. The opacity profile's lookup and hit counters need every lookup
    // in partition(): it traces the static set as draws.
    g.statics.resetStatistics();
    // Hardware face culling changes one-sided coverage: the kept static set
    // proves its partitions again (prepare() reads the flag set here).
    if (options.hardwareFaceCulling != g.opacityCache.oneSidedOpaqueEnabled()) {
      g.opacityCache.setOneSidedOpaque(options.hardwareFaceCulling);
      g.statics.invalidate();
    }
    // Opacity micromaps likewise, up to the device's subdivision limit.
    const uint32_t micromapLevel = options.opacityMicromaps && g.micromapLevelLimit
                                       ? std::clamp(options.opacityMicromapLevel, 1u, g.micromapLevelLimit)
                                       : 0u;
    if (micromapLevel != g.opacityCache.micromapLevelEnabled()) {
      g.opacityCache.setMicromapLevel(micromapLevel);
      g.statics.invalidate();
    }
    // Micromaps baked in the background since the last frame replace their
    // pending partitions before this frame looks any up.
    g.opacityCache.collectMicromaps();
    // View models move into the world camera's view (Draw::viewModel) before
    // the tracer and the raster overlays see the frame's draws.
    if (options.viewModel)
      resources.applyViewModel(options.viewModelScale);
    Clock::time_point prepared{};
    // The water near the camera moves: its meshes join the frame's draws.
    scene::WaterFrame water;
    if (options.waterWaves && !g.software && !options.accumulate && resources.cameraValid()) {
      const auto eye = scene::inverse(resources.view());
      water = g.waterBodies.update(resources, eye.data() + 12, std::min(options.volumetricUpAxis, 2u),
                                   std::max(options.sceneScale, 1e-6f), options.waterSpray > 0,
                                   &resources.camera(REMIXAPI_CAMERA_TYPE_WORLD)[0]);
    }
    // Blood: its tiles join the frame's draws.
    scene::BloodFrame blood;
    if (options.blood && !g.software && !options.accumulate) {
      static const auto began = std::chrono::steady_clock::now();
      blood = g.bloodPatches.update(resources, resources.flowRender().splatters,
                                    {options.bloodAmount, options.bloodTexel, options.bloodTiles, options.bloodFly},
                                    std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count() + 1,
                                    std::min(options.volumetricUpAxis, 2u), std::max(options.sceneScale, 1e-6f));
    } else if (!options.blood && g.bloodPatches.tiles())
      g.bloodPatches.clear();
    scene::TraceFrame frame;
    if (profile) {
      resources.expandStatic();
      frame = scene::prepareTraceFrame(resources.draws(), seconds, filterEmission, g.surfaceEmissionCache);
      prepared = Clock::now();
      for (auto instance : frame.instances)
        for (auto &surface : instance)
          surface.opacity = g.opacityCache.partition(surface.draw, surface.uv);
    } else {
      frame = scene::prepareSceneFrame(resources, &g.statics, g.opacityCache, g.workers.get(), false, seconds,
                                       filterEmission, g.surfaceEmissionCache);
    }
    frame.water = std::move(water);
    frame.blood = std::move(blood);
    const auto classified = Clock::now();
    m_gpu->opacityCache.prune();
    const auto pruned = Clock::now();
    if (std::getenv("REMIX_OPACITY_DIAGNOSTICS")) {
      uint64_t reasons[scene::OpacityPartition::Count] = {}, mixed = 0;
      // Micromaps and their micro-triangles, per surface like the reasons.
      uint64_t micromaps = 0, microOpaque = 0, microTransparent = 0, microUnknown = 0;
      auto count = [&](const scene::TraceFrame::Surface &surface) {
        const auto &partition = surface.opacity;
        mixed += partition->key[0] == 2;
        if (const auto &micromap = partition->micromap) {
          ++micromaps;
          microOpaque += micromap->opaque;
          microTransparent += micromap->transparent;
          microUnknown += micromap->unknown;
        }
        for (unsigned i = 0; i < scene::OpacityPartition::Count; ++i)
          reasons[i] += partition->reasons[i];
      };
      for (const auto &instance : frame.instances)
        for (const auto &surface : instance)
          count(surface);
      if (frame.staticUnits)
        for (const uint32_t slot : g.statics.order())
          if (!g.statics.units()[slot].singular)
            for (const auto &surface : g.statics.units()[slot].surfaces)
              count(surface);
      std::fprintf(stderr, "OPACITY mixed_surfaces=%llu", static_cast<unsigned long long>(mixed));
      const char *names[] = {"solid",   "one_sided",       "blended",          "transmission",   "alpha_test",
                             "invalid", "missing_texture", "texture_boundary", "texture_cutout", "scrolling"};
      for (unsigned i = 0; i < scene::OpacityPartition::Count; ++i)
        std::fprintf(stderr, " %s=%llu", names[i], static_cast<unsigned long long>(reasons[i]));
      std::fprintf(stderr,
                   " micromaps=%llu micro_opaque=%llu micro_transparent=%llu micro_unknown=%llu bakes_queued=%llu"
                   " bakes_installed=%llu\n",
                   static_cast<unsigned long long>(micromaps), static_cast<unsigned long long>(microOpaque),
                   static_cast<unsigned long long>(microTransparent), static_cast<unsigned long long>(microUnknown),
                   static_cast<unsigned long long>(g.opacityCache.micromapBakeCount()),
                   static_cast<unsigned long long>(g.opacityCache.micromapInstallCount()));
    }
    const auto stageStart = Clock::now();
    auto &staged = frame.lighting;
    staged.combined = std::move(m_gpu->lightBvh);
    staged.history = std::move(m_gpu->emissionHistory);
    staged.visibility = std::move(m_gpu->lightVisibility);
    staged.staged = true;
    const auto mode = options.freezeEmissiveRadiance ? 2u : options.stabilizeEmissiveLighting ? 1u : 0u;
    staged.history.begin(resources.temporalEpoch().world, frame.seconds,
                         options.emissiveLights && options.localLights ? mode : 0u);
    const auto lightStart = Clock::now();
    const auto stageEnd = lightStart;
    // The sphere lights, the static set's emitters where the set keeps them,
    // then the frame's own (the light tree orders its input itself), kept from
    // frame to frame: what changed is gathered again, and named to the trees.
    auto &spheres = m_gpu->sphereInput;
    if (options.torchLights)
      resources.copySphereLights(spheres);
    else
      spheres.clear();
    auto &changes = m_gpu->lightChanges;
    const auto &lights = m_gpu->lightGather.gather(spheres, frame, frame.staticUnits ? &g.statics : nullptr,
                                                   staged.history, {options.emissiveLights, filterEmission}, changes);
    const auto sphereCount = m_gpu->lightGather.sphereCount();
    staged.history.end();
    staged.hasEmissive = lights.size() > sphereCount;
    const auto gathered = Clock::now();
    const auto lightCount = uint32_t(lights.size());
    // Per-family trees also for torch-only scenes: a split denoiser needs them.
    if (options.separateLocalLighting && options.separateLocalLighting != 3) {
      staged.torch = std::move(m_gpu->torchBvh);
      staged.emissive = std::move(m_gpu->emissiveBvh);
      staged.families = true;
      staged.emissive.setClusterSize(options.emissiveClusterSize);
      staged.torch.setPowerExponent(options.lightPowerExponent);
      staged.emissive.setPowerExponent(options.lightPowerExponent);
      // Each family's part of the changes, in its own indices.
      auto &part = m_gpu->familyChanges;
      const auto family = [&](uint32_t begin, uint32_t end) {
        part.serial = changes.serial;
        part.previous = changes.previous;
        part.appended = end == lightCount ? changes.appended : 0; // the appended lights are emitters, at the end
        part.ranges.clear();
        for (const auto &[first, last] : changes.ranges)
          if (first < end && last > begin)
            part.ranges.emplace_back(std::max(first, begin) - begin, std::min(last, end) - begin);
        return &part;
      };
      staged.torch.update(std::span(lights).first(sphereCount), family(0, uint32_t(sphereCount)));
      staged.emissive.update(std::span(lights).subspan(sphereCount), family(uint32_t(sphereCount), lightCount));
    }
    const auto split = Clock::now();
    staged.combined.setClusterSize(options.emissiveClusterSize);
    staged.combined.setPowerExponent(options.lightPowerExponent);
    staged.combined.update(lights, &changes);
    {
      std::lock_guard lock(scene::g_lightTreeSaveMutex);
      if (!scene::g_lightTreeSavePath.empty()) {
        staged.combined.save(scene::g_lightTreeSavePath.c_str());
        scene::g_lightTreeSavePath.clear();
      }
    }
    const auto treed = Clock::now();
    staged.visibility.update(resources.visibilityPartition(), staged.combined,
                             options.lightVisibilityCulling && options.localLights, .1f / options.sceneScale);
    {
      const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
      const auto end = Clock::now();
      const trace::SceneCosts costs{ms(start, end),           ms(start, classified),  ms(classified, pruned),
                                    ms(stageStart, stageEnd), ms(stageEnd, gathered), ms(gathered, split),
                                    ms(split, treed),         ms(treed, end)};
      auto &totals = trace::g_sceneCosts;
      auto &sum = totals.sum;
      sum.total += costs.total, sum.frame += costs.frame, sum.prune += costs.prune, sum.stage += costs.stage;
      sum.gather += costs.gather, sum.split += costs.split, sum.tree += costs.tree, sum.visibility += costs.visibility;
      ++totals.frames;
      if (costs.total > totals.slowest.total) {
        totals.slowest = costs;
        totals.lights = lightCount;
      }
    }
    staged.emittingInstances = frame.emittingInstances;
    staged.dynamicEmittingInstances = frame.dynamicEmittingInstances;
    staged.updateMilliseconds = std::chrono::duration<double, std::milli>(Clock::now() - lightStart).count();
    if (profile) {
      const auto end = Clock::now();
      const auto count = m_gpu->opacityCache.takeStatistics();
      if (auto *file = std::fopen(profile, "a")) {
        if (!std::ftell(file))
          std::fprintf(file, "prepare_ms,opacity_ms,prune_ms,lights_ms,lookups,hits,proofs,triangles,"
                             "evictions,owners,textures\n");
        auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        std::fprintf(
            file, "%.6f,%.6f,%.6f,%.6f,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", ms(start, prepared),
            ms(prepared, classified), ms(classified, pruned), ms(pruned, end), (unsigned long long)count.lookups,
            (unsigned long long)count.hits, (unsigned long long)count.proofs, (unsigned long long)count.triangles,
            (unsigned long long)count.evictions, (unsigned long long)count.owners, (unsigned long long)count.textures);
        std::fclose(file);
      }
    }
    return frame;
  }

  void PathTracer::returnScene(scene::TraceFrame &frame) const {
    auto &lighting = frame.lighting;
    if (!lighting.staged)
      return;
    auto &g = *m_gpu;
    g.lightBvh = std::move(lighting.combined);
    g.emissionHistory = std::move(lighting.history);
    g.lightVisibility = std::move(lighting.visibility);
    if (lighting.families) {
      g.torchBvh = std::move(lighting.torch);
      g.emissiveBvh = std::move(lighting.emissive);
    }
    lighting.staged = false;
  }

  // The frame's mesh views, in draw order: pass 0 finds the views whose lookup
  // changes nothing (unstreamed and up to date) on workers, together with the
  // opacity partitions; pass 1 looks up the rest serially (new views,
  // conversions and streamed lineages, whose transfers depend on order); the
  // CPU halves of the conversions (skinning, BLAS input assembly and hashing)
  // run on workers, and the uploads follow in draw order.
  void PathTracer::Gpu::TableViews::resolveViews(const std::vector<Span> &instances,
                                                 std::vector<const MeshView *> &views) {
    auto &g = *gpu;
    const size_t count = instances.size();
    size_t partitionTotal = 0;
    g.partitionOffsets.resize(count);
    for (size_t index = 0; index < count; ++index) {
      g.partitionOffsets[index] = partitionTotal;
      partitionTotal += instances[index][0].draw.mesh->surfaces.size();
    }
    g.partitionStorage.assign(partitionTotal, nullptr); // Stable: conversions keep pointers.
    g.instanceViews.resize(count);
    {
      ScopedTicks time{g.geometryTicks};
      constexpr size_t instancesPerTask = 512;
      g.workers->run((count + instancesPerTask - 1) / instancesPerTask, [&](size_t task) {
        for (size_t index = task * instancesPerTask; index < std::min(count, (task + 1) * instancesPerTask); ++index) {
          const auto instance = instances[index];
          auto *partitions = g.partitionStorage.data() + g.partitionOffsets[index];
          for (const auto &preparedSurface : instance)
            partitions[preparedSurface.draw.surfaceIndex] = preparedSurface.opacity.get();
          const auto &draw = instance[0].draw;
          g.instanceViews[index] = {g.findView(draw, partitions, draw.mesh->surfaces.size()), -1};
        }
      });
    }
    size_t pendingConversions = 0;
    for (size_t index = 0; index < count; ++index) {
      if (g.instanceViews[index].view)
        continue;
      const auto &draw = instances[index][0].draw;
      if (pendingConversions == g.conversions.size())
        g.conversions.emplace_back();
      bool convert = false;
      auto &view = g.meshView(draw, g.partitionStorage.data() + g.partitionOffsets[index], draw.mesh->surfaces.size(),
                              g.conversions[pendingConversions], convert);
      g.instanceViews[index] = {&view, convert ? int32_t(pendingConversions++) : -1};
    }
    if (pendingConversions) {
      ScopedTicks time{g.geometryTicks};
      g.workers->run(pendingConversions, [&](size_t i) { convertMesh(g.conversions[i]); });
    }
    views.resize(count);
    for (size_t index = 0; index < count; ++index) {
      if (g.instanceViews[index].conversion >= 0)
        g.commitMesh(command, g.conversions[g.instanceViews[index].conversion]);
      views[index] = g.instanceViews[index].view;
    }
    // The conversions' storage is kept for the next frame, but not all that a
    // load once filled: the first ones serve what deforms every frame.
    if (pendingConversions) {
      constexpr size_t kept = 64 * 1024 * 1024;
      size_t bytes = 0;
      for (auto &conversion : g.conversions) {
        bytes += conversion.data.bytes();
        if (bytes > kept) {
          bytes -= conversion.data.bytes();
          conversion.data = {};
        }
      }
    }
    // SCCR shell data of these instances' displaced static surfaces, before
    // their tables are filled.
    g.requestShells(instances, views);
    g.buildShells(command);
  }

  bool PathTracer::Gpu::TableViews::findViews(const std::vector<Span> &instances,
                                              std::vector<const MeshView *> &views) {
    auto &g = *gpu;
    views.resize(instances.size());
    std::vector<const scene::OpacityPartition *> partitions;
    for (size_t index = 0; index < instances.size(); ++index) {
      const auto instance = instances[index];
      const auto &draw = instance[0].draw;
      partitions.assign(draw.mesh->surfaces.size(), nullptr);
      for (const auto &preparedSurface : instance)
        partitions[preparedSurface.draw.surfaceIndex] = preparedSurface.opacity.get();
      views[index] = g.findView(draw, partitions.data(), partitions.size());
      if (!views[index])
        return false;
    }
    return true;
  }

  PathTracer::StaticStatistics PathTracer::staticStatistics() const {
    auto out = m_gpu->staticStatistics;
    const auto &sync = m_gpu->statics.statistics();
    out.changes = sync.changes;
    out.syncMilliseconds = sync.milliseconds;
    return out;
  }

  void PathTracer::setStaticValidation(bool enabled) {
    m_gpu->staticValidation = enabled;
    if (!enabled)
      m_gpu->staticMismatchLogged = false;
  }

  void PathTracer::prepare(VkCommandBuffer command, RasterRenderer &resources, const TraceOptions &options,
                           scene::TraceFrame &scene) {
    auto &g = *m_gpu;
    measured(g.breakdown.postMilliseconds, [&] { g.postProcessing->begin(command); });
    g.prepare(command, resources, options, scene);
    ScopedMilliseconds post{g.breakdown.postMilliseconds};
    const auto hdr = g.upscaler && !g.debugView ? g.upscaler->output() : upscale::Input{g.world->handle, g.world->view};
    // Motion blur, into the frame itself, so exposure, bloom and the composite
    // read it blurred. Of a frame just traced (one shown again is blurred
    // already), with the denoiser's motion vectors; not of a diagnostic view.
    if (options.motionBlur && g.rendered && g.denoiser && !g.debugView && !options.debugView && !options.shadowDebug &&
        !options.sharcDebug && !options.validation) {
      if (!g.motionBlur)
        g.motionBlur = std::make_unique<postfx::MotionBlur>(g.physical, g.device);
      const bool upscaled = bool(g.upscaler);
      g.motionBlur->record(command, g.frameIndex,
                           {.color = hdr,
                            .format = upscaled ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT,
                            .display = upscaled ? g.displayExtent : g.extent,
                            .motion = g.denoiser->image(denoise::Motion),
                            .depth = g.denoiser->image(denoise::Depth),
                            // (pathtrace.comp: a = 1 where the camera's line of sight met a view model.)
                            .mask = g.denoiser->image(denoise::PbrSpecularFactor),
                            .guides = g.extent,
                            .frame = g.motionBlurFrame++},
                           {.shutter = options.motionBlurShutter,
                            .samples = options.motionBlurSamples,
                            .maskedOnly = options.motionBlurViewModelOnly});
    }
    // The convolution bloom's sky mask: the NUMOS sky, where the camera ray
    // missed (the denoiser's opaque depth, as the NUMOS composite tests it),
    // apart from the sun's disc.
    postfx::MeterInputs postInputs;
    if (options.convolutionBloom && options.convolutionSkyMask && g.skyComposited && g.denoiser && !g.debugView) {
      auto &sky = postInputs.sky;
      sky.depth = g.denoiser->image(denoise::OpaqueDepth).view;
      sky.guides = g.extent;
      std::copy_n(g.skyMaskCamera.data(), 16, sky.inverseCamera);
      for (int i = 0; i < 3; ++i)
        sky.sun[i] = -g.pendingSun[i]; // pendingSun: the direction the sunlight travels
      sky.sunDiameter = g.pendingSun[6];
    }
#if REMIX_HAS_NUMOS
    if (g.skyApplied && g.numosSky && g.skySettings.radianceScale > 0)
      postInputs.candelas = g.numosSky->luxPerUnit() / g.skySettings.radianceScale;
#endif
    g.postProcessing->record(command, hdr, postfx::settings(options), resources.temporalEpoch(), g.rendered,
                             (g.postProcessing == g.postFallback.get() && !g.retainPostExposure) || options.debugView ||
                                 options.shadowDebug || options.sharcDebug || options.validation,
                             -1, g.stats.sceneGeneration, postInputs);

    const bool neuralUpliftActive = options.neuralUplift && g.tonemapPass && g.tonemapTarget;
    if (neuralUpliftActive) {
      if (g.rendered || !g.neuralUpliftValid) {
        VkClearValue clear[2] = {};
        clear[1].depthStencil.depth = 1.0f;
        VkRenderPassBeginInfo rpInfo{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                     .renderPass = g.tonemapPass,
                                     .framebuffer = g.tonemapFramebuffer,
                                     .renderArea = {{0, 0}, g.displayExtent},
                                     .clearValueCount = 2,
                                     .pClearValues = clear};
        vkCmdBeginRenderPass(command, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

        if (g.upscaler && !g.debugView) {
          g.upscaler->composite(command, g.display, g.postProcessing->bindings(), g.viewEffectsValid);
        } else {
          VkViewport viewport = {0, 0, float(g.displayExtent.width), float(g.displayExtent.height), 0, 1};
          VkRect2D scissor = {{0, 0}, g.displayExtent};
          vkCmdSetViewport(command, 0, 1, &viewport);
          vkCmdSetScissor(command, 0, 1, &scissor);
          vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &g.set, 0, nullptr);
          const auto postSet = g.postProcessing->bindings();
          vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 1, 1, &postSet, 0, nullptr);
          for (uint32_t i = 0; i < 2; ++i) {
            struct {
              uint32_t additive, falseColor, width, height, display;
              float peakNits, paperWhiteNits;
            } push{i,
                   uint32_t(g.falseColorView),
                   g.displayExtent.width,
                   g.displayExtent.height,
                   g.display.mode(),
                   g.display.peakNits,
                   g.display.paperWhiteNits};
            static_assert(sizeof(push) <= featuresOffset);
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.tonemapComposite[i]);
            vkCmdPushConstants(command, g.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
            vkCmdDraw(command, 3, 1, 0, 0);
          }
        }
        vkCmdEndRenderPass(command);

        VkImageMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                     .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                     .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .image = g.tonemapTarget->handle,
                                     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);

        if (!g.neuralUplift) {
          g.neuralUplift = std::make_unique<upscale::NeuralUplift>();
        }
        upscale::NeuralUpliftSettings nuSettings;
        nuSettings.enable = options.neuralUplift;
        nuSettings.passes = options.neuralUpliftPasses;
        nuSettings.preset = options.neuralUpliftPreset;
        nuSettings.style = options.neuralUpliftStyle;
        nuSettings.intensity = options.neuralUpliftIntensity;
        nuSettings.styleStrength = options.neuralUpliftStyleStrength;
        nuSettings.localStructureStrength = options.neuralUpliftLocalStructureStrength;
        nuSettings.skinStructureStrength = options.neuralUpliftSkinStructureStrength;
        nuSettings.autoMask = options.neuralUpliftAutoMask;
        nuSettings.depthInverted = options.neuralUpliftDepthInverted;
        nuSettings.motionVectorScale = options.neuralUpliftMotionVectorScale;
        nuSettings.featureId = options.neuralUpliftFeatureId;
        nuSettings.bypassCallerCheck = options.neuralUpliftBypassCallerCheck;

        auto d = g.denoiser ? g.denoiser->image(denoise::Depth) : upscale::Input{};
        auto m = g.denoiser ? g.denoiser->image(denoise::Motion) : upscale::Input{};

        if (g.ngx)
          g.ngx->initializeDevice();
        g.neuralUplift->initialize(g.ngx ? g.ngx->instanceHandle() : VK_NULL_HANDLE, g.physical, g.device,
                                   g.queueFamily, g.displayExtent, nuSettings);

        const bool resetHistory = !g.neuralUpliftValid || g.temporalFrame.flags[0] != 0;
        g.neuralUplift->record(command, g.tonemapTarget->handle, g.tonemapTarget->view, d.image, d.view, m.image,
                               m.view, g.extent, g.pendingProjection.data(), nuSettings, resetHistory);

        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
        g.neuralUpliftValid = true;
      }
      g.neuralUpliftRan = true;
    } else {
      g.neuralUpliftRan = false;
      g.neuralUpliftValid = false;
    }
  }

  void PathTracer::record(VkCommandBuffer command) {
    auto &g = *m_gpu;
    if (g.neuralUpliftRan && g.blitPipeline) {
      VkViewport viewport = {0, 0, float(g.displayExtent.width), float(g.displayExtent.height), 0, 1};
      VkRect2D scissor = {{0, 0}, g.displayExtent};
      vkCmdSetViewport(command, 0, 1, &viewport);
      vkCmdSetScissor(command, 0, 1, &scissor);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.blitPipeline);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.blitLayout, 0, 1, &g.blitSet, 0, nullptr);
      const uint32_t push[] = {0u, uint32_t(!g.upscaler)};
      vkCmdPushConstants(command, g.blitLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), push);
      vkCmdDraw(command, 3, 1, 0, 0);
      g.neuralUpliftRan = false;
      return;
    }
    if (g.upscaler && !g.debugView) {
      g.upscaler->composite(command, g.display, g.postProcessing->bindings(), g.viewEffectsValid);
      return;
    }
    VkViewport viewport = {0, 0, float(g.displayExtent.width), float(g.displayExtent.height), 0, 1};
    VkRect2D scissor = {{0, 0}, g.displayExtent};
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &scissor);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 1, &g.set, 0, nullptr);
    const auto postSet = g.postProcessing->bindings();
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 1, 1, &postSet, 0, nullptr);
    for (uint32_t i = 0; i < 2; ++i) {
      struct {
        uint32_t additive, falseColor, width, height, display;
        float peakNits, paperWhiteNits;
      } push{i,
             uint32_t(g.falseColorView),
             g.displayExtent.width,
             g.displayExtent.height,
             g.display.mode(),
             g.display.peakNits,
             g.display.paperWhiteNits};
      static_assert(sizeof(push) <= featuresOffset);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.composite[i]);
      vkCmdPushConstants(command, g.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
      vkCmdDraw(command, 3, 1, 0, 0);
    }
    // A debug view draws its render resolution image itself: what is drawn
    // over it still tests the depth it tests over the finished picture.
    if (g.upscaler)
      g.upscaler->composite(command, g.display, g.postProcessing->bindings(), false, true);
  }

} // namespace remix
