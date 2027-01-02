#include "scene/trace_frame.h"
#include "scene/emission.h"
#include "scene/static_scene.h"
#include <remix/remix_native_ext.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <tuple>

namespace remix::scene {
  TraceFrame prepareTraceFrame(const std::vector<Draw> &draws, double seconds, bool filterEmission,
                               SurfaceEmissionCache &emissionCache, const StaticScene *statics) {
    using Clock = std::chrono::steady_clock;
    const bool timed = sceneTimings();
    auto mark = timed ? Clock::now() : Clock::time_point{};
    const auto spent = [&](double &into) {
      if (!timed)
        return;
      const auto now = Clock::now();
      into += std::chrono::duration<double, std::milli>(now - mark).count();
      mark = now;
    };
    auto &costs = g_frameCosts;
    TraceFrame frame;
    frame.seconds = seconds;
    // Group whole mesh submissions, then sort persistent identities so caller
    // order is immaterial. Legacy identities must not collide with explicit IDs.
    for (const auto &draw : draws)
      if (draw.instanceId)
        frame.persistentIds.insert(draw.instanceId);
    spent(costs.ids);
    uint64_t legacy = UINT64_MAX, legacyId = 0;
    frame.instances.reserve(draws.size());
    for (const auto &draw : draws) {
      if (!draw.traced())
        continue;
      if (!draw.surfaceIndex)
        frame.instances.start();
      if (frame.instances.empty())
        throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      auto copy = draw;
      // Paint layers remain candidate geometry so lighting/shadow rays can resolve
      // the receiving surface. Authored glass retains its thin-sheet semantics.
      // As in Remix, a decal category only becomes paint when blending is on.
      // Captures can label ordinary opaque walls with the same category.
      copy.decal = draw.decal && draw.blend.enabled && !draw.material->transmission;
      if (!draw.instanceId) {
        if (!draw.surfaceIndex) {
          while (frame.persistentIds.count(legacy) || (statics && statics->hasId(legacy)))
            --legacy;
          legacyId = legacy--;
        }
        copy.instanceId = legacyId;
      }
      frame.instances.push({std::move(copy)});
    }
    spent(costs.instances);
    const auto order = [](const auto &a, const auto &b) {
      return std::tie(a[0].draw.classification, a[0].draw.instanceId, a[0].draw.instanceIndex) <
             std::tie(b[0].draw.classification, b[0].draw.instanceId, b[0].draw.instanceIndex);
    };
    // Keys are unique (checked below), so the order is the same either way;
    // retained replay usually submits it already.
    if (!frame.instances.sorted(order))
      frame.instances.sort(order);
    for (size_t i = 1; i < frame.instances.size(); ++i) {
      const auto &a = frame.instances[i - 1][0].draw, &b = frame.instances[i][0].draw;
      if (a.instanceId == b.instanceId && a.instanceIndex == b.instanceIndex)
        throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    if (statics)
      for (const auto &instance : frame.instances)
        if (statics->contains(instance[0].draw.instanceId, instance[0].draw.instanceIndex))
          throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    // Singular transforms cannot produce valid Vulkan instances or emitters.
    frame.instances.erase([](const auto &instance) {
      const auto &m = instance[0].draw.model;
      const float det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) +
                        m[8] * (m[1] * m[6] - m[5] * m[2]);
      return std::abs(det) < 1e-12f;
    });
    spent(costs.sort);
    frame.emitterFirst.reserve(frame.instances.size() + 1);
    // As many as last frame: growing the list copied megabytes.
    frame.emitters.reserve(emissionCache.emitterHint);
    for (auto instance : frame.instances) {
      frame.emitterFirst.push_back(uint32_t(frame.emitters.size()));
      bool emitting = false, dynamicEmitting = false;
      for (auto &surface : instance) {
        const auto &draw = surface.draw;
        const auto &material = *draw.material;
        surface.uv = surfaceTexcoord(draw, seconds, surface.animationFrame);
        // A view model's emission is seen, not sampled: it lights nothing
        // from where it is placed (shrunk toward the eye).
        frame.viewModel |= draw.viewModel;
        if (!emissionCache.enabled || draw.viewModel || material.suppressEmissionLight ||
            (draw.alphaOverride && draw.compare == 0) ||
            (material.emission[0] <= 0 && material.emission[1] <= 0 && material.emission[2] <= 0))
          continue;
        // Emitters of a draw whose texcoords move are estimated at rest, once
        // rather than a frame: along a scroll its triangles' mean emission
        // barely changes.
        uint32_t restingFrame = 0;
        const auto reduction = emissionCache.reduce(
            draw, draw.texcoordMoves() ? surfaceTexcoord(draw, seconds, restingFrame, false) : surface.uv);
        // (A portal rim's lights are not its reduction's triangles: none to filter.)
        const bool animated = filterEmission && bool(material.emissionTexture) && !material.portalRim;
        // An instance the host identified as dynamic: its emitters stay in the
        // light tree's dynamic part (LightBvh).
        const bool dynamic =
            draw.classification == REMIXAPI_INSTANCE_DYNAMIC_EXT && frame.persistentIds.count(draw.instanceId) != 0;
        if (!reduction->empty()) {
          frame.emitters.push_back(
              {emissionCache.emitters(draw, reduction), reduction, animated, dynamic, draw.surface});
          frame.emitterCount += reduction->size();
        }
        emitting |= !reduction->empty();
        dynamicEmitting |= dynamic && !reduction->empty();
      }
      frame.emittingInstances += emitting;
      frame.dynamicEmittingInstances += dynamicEmitting;
    }
    frame.emitterFirst.push_back(uint32_t(frame.emitters.size()));
    spent(costs.emitters);
    costs.draws += draws.size();
    costs.emitterCount += frame.emitterCount;
    emissionCache.emitterHint = frame.emitters.size();
    emissionCache.prune();
    spent(costs.emitterPrune);
    return frame;
  }
} // namespace remix::scene
