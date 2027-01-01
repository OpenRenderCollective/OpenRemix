// Particle emitters in the frame (remix_particles_ext.h): the registry's
// frame published at Present, simulated before the target pass and drawn over
// the world.
#include "runtime/runtime.h"
#include "scene/particle_systems.h"
#include "scene/particles.h"
#include <SDL3/SDL_log.h>
#include <algorithm>
#include <cstring>

namespace remix {
  void RemixNativeRuntime::publishParticles() {
    const auto now = std::chrono::steady_clock::now();
    const double seconds = m_particleClock == std::chrono::steady_clock::time_point{}
                               ? 0.0
                               : std::chrono::duration<double>(now - m_particleClock).count();
    m_particleClock = now;
    const auto &settings = m_profiles.current();
    const auto &p = settings.particles;
    auto &registry = scene::particles();
    registry.setRendered(m_particles != nullptr);
    if (m_particles) {
      // The last completed frame's counts, and its passes' time when timed.
      auto report = m_particles->report();
      const auto &timings = m_gpuTimers.latest();
      if (timings.available)
        for (const auto &pass : timings.passes)
          if (pass.depth == 0 && std::strncmp(pass.name, "Particles", 9) == 0)
            report.milliseconds += float(pass.milliseconds);
      registry.report(report);
    }
    scene::ParticleRegistry::PublishSettings publish;
    publish.enabled = p.enabled && m_particles != nullptr;
    publish.seconds = seconds;
    publish.budget = p.budget;
    publish.spawnBudget = p.spawnBudget;
    publish.metersPerUnit = settings.trace.sceneScale;
    // Auto (3) is resolved by the path tracer from the camera.
    publish.upAxis = settings.trace.volumetricUpAxis < 3 ? settings.trace.volumetricUpAxis : m_particleUpAxis;
    // The sky's weather when it runs (the game's or its preset's), else the setting.
    const auto sky = skyState();
    publish.precipitation = sky.active ? sky.precipitation : p.precipitation;
    publish.rain = p.rain;
    publish.snow = p.snow;
    publish.shelter = p.shelter;
    publish.followWeather = p.followWeather;
    publish.intensity = p.intensity;
    m_particleFrame = registry.publish(publish);
    // The instances' particle systems: without the tracer (its scene, its
    // light) their emitters are plain instances, as with the setting off.
    m_systemFrame =
        scene::particleSystems().publish({.enabled = publish.enabled && p.systems && m_pathTracer && m_rayQueries,
                                          .seconds = seconds,
                                          .timeScale = p.timeScale,
                                          .capacity = p.budget,
                                          .spawnBudget = p.spawnBudget,
                                          .metersPerUnit = publish.metersPerUnit,
                                          .upAxis = publish.upAxis});
  }

  void RemixNativeRuntime::prepareParticleSystems() {
    const auto &p = m_profiles.current().particles;
    const bool live = m_systemFrame.enabled && m_systemFrame.live && !m_loading;
    // The light around them is kept for two seconds after the last one: what
    // follows a pause that short finds it.
    if (live)
      m_systemsSeen = m_particleClock;
    const bool lit = m_systemFrame.enabled && m_particleClock - m_systemsSeen < std::chrono::seconds(2);
    m_pathTracer->setOverlayCells(lit ? p.systemLightInterval : 0, p.systemLightSparse);
    PathTracer::Reflections draw;
    if (live && p.reflections && m_particleSystems)
      draw = [this](VkCommandBuffer command, const PathTracer::ReflectionInputs &in) {
        particles::ReflectionTarget target{in.extent,   in.reconstruction, in.hitDistanceScale, in.target, in.diffuse,
                                           in.specular, in.normal,         in.hitDistance,      in.depth,  in.mirrors};
        target.mirrored = in.mirrored;
        target.inverseCameraRelative = in.inverseCameraRelative;
        target.view = in.view;
        std::copy_n(in.eye, 3, target.eye);
        std::copy_n(in.jitter, 2, target.jitter);
        return m_particleSystems->reflect(command, target);
      };
    m_pathTracer->setReflections(std::move(draw));
  }

  bool RemixNativeRuntime::simulateParticles(VkCommandBuffer buffer) {
    m_particlesDrawn = simulateEmitters(buffer);
    m_systemsDrawn = simulateParticleSystems(buffer);
    if (m_particlesDrawn || m_systemsDrawn)
      // Soft edges sample the scene's depth.
      renderer().requestSceneDepth();
    return m_particlesDrawn || m_systemsDrawn;
  }

  bool RemixNativeRuntime::simulateParticleSystems(VkCommandBuffer buffer) {
    auto &raster = renderer();
    particles::SystemInputs inputs;
    if (!m_systemFrame.enabled || !m_systemFrame.live || m_loading || !raster.cameraValid() || !m_pathTracer) {
      if (m_particleSystems && !m_loading)
        m_particleSystems->simulate(buffer, {}, inputs, {}, m_renderPass); // forgets its particles
      return false;
    }
    if (!m_particleSystems) {
      m_particleSystems = std::make_unique<particles::Systems>(m_physicalDevice, m_device);
      m_particleSystems->selectFrame(m_frameIndex);
    }
    const auto &p = m_profiles.current().particles;
    const auto &options = m_traceOptions;
    const auto lighting = m_pathTracer->overlayLighting();
    inputs.viewProjection = raster.camera(REMIXAPI_CAMERA_TYPE_WORLD);
    inputs.view = raster.view(REMIXAPI_CAMERA_TYPE_WORLD);
    inputs.upAxis = lighting.upAxis;
    inputs.scene = lighting.scene;
    inputs.cells = lighting.volumeCells;
    std::copy_n(lighting.volumeEye, 3, inputs.cellEye);
    inputs.cellUnits = lighting.volumeCellUnits;
    inputs.cellsPerSide = lighting.volumeCellsPerSide;
    inputs.cellLevels = lighting.volumeLevels;
    inputs.cellStamps = lighting.volumeStamps;
    inputs.cellStamp = lighting.volumeStamp;
    // Until the cells are lit (their pass compiles): the sun's mean over all
    // directions, unshadowed, in the cells' unit (volume.glsl), and a plain sky's.
    for (int i = 0; i < 3; ++i)
      inputs.ambient[i] = lighting.sunRadiance[i] * lighting.sunMedium * .25f +
                          (lighting.skyRadiance[3] > 0 ? 0.f : .5f * lighting.skyRadiance[i]);
    inputs.lightScale = p.systemLightScale;
    inputs.exposure = options.exposure * (options.autoExposure ? postProcessingStatistics().exposure : 1.f);
    inputs.glowLevel = options.glowDisplayLevel;
    const auto display = displayOutput();
    inputs.display[0] = display.mode();
    std::memcpy(&inputs.display[1], &display.peakNits, sizeof(float));
    std::memcpy(&inputs.display[2], &display.paperWhiteNits, sizeof(float));
    inputs.metersPerUnit = options.sceneScale;
    inputs.reflections = p.reflections;
    const auto texture = [&raster](const std::shared_ptr<scene::Material> &material, VkCommandBuffer command) {
      const auto image = raster.sampledMaterial(material, command);
      return particles::Systems::Picture{image, raster.textureSrgb(material->texture.get())};
    };
    // With the pass timers on, what there is of it every ten seconds.
    if (const double now = std::chrono::duration<double>(m_particleClock - m_particleStart).count();
        m_gpuTimersEnabled && now - m_systemsLogged >= 10) {
      m_systemsLogged = now;
      SDL_Log(
          "Particle systems: %u looks, %u particles, %zu born this frame, %u past the spawn budget, %u past the pool, "
          "light from %s",
          m_systemFrame.live, m_particleSystems->live(), m_systemFrame.births.size(), m_systemFrame.dropped,
          m_particleSystems->dropped(), inputs.cells ? "the volumetric cells" : "the sun and sky alone");
    }
    return m_particleSystems->simulate(buffer, m_systemFrame, inputs, texture, m_renderPass);
  }

  bool RemixNativeRuntime::simulateEmitters(VkCommandBuffer buffer) {
    if (!m_particles)
      return false;
    auto &raster = renderer();
    particles::FrameInputs inputs;
    if (!m_particleFrame.enabled) {
      // A disabled frame forgets the particles.
      m_particles->simulate(buffer, m_particleFrame, inputs, {}, m_renderPass);
      return false;
    }
    if (m_loading || !raster.cameraValid() || m_particleFrame.emitters.empty()) {
      m_particles->defer(m_particleFrame);
      return false;
    }
    inputs.viewProjection = raster.camera(REMIXAPI_CAMERA_TYPE_WORLD);
    inputs.view = raster.view(REMIXAPI_CAMERA_TYPE_WORLD);
    inputs.time = float(std::chrono::duration<double>(std::chrono::steady_clock::now() - m_particleStart).count());
    inputs.metersPerUnit = m_traceOptions.sceneScale;
    inputs.upAxis = m_traceOptions.volumetricUpAxis < 3 ? m_traceOptions.volumetricUpAxis : m_particleUpAxis;
    // Shown as the composite shows the scene (displayColor).
    const auto display = displayOutput();
    inputs.display[0] = display.mode();
    std::memcpy(&inputs.display[1], &display.peakNits, sizeof(float));
    std::memcpy(&inputs.display[2], &display.paperWhiteNits, sizeof(float));
    if (m_pathTracer && m_backend != 0) {
      const auto lighting = m_pathTracer->overlayLighting();
      for (int i = 0; i < 3; ++i) {
        inputs.sunDirection[i] = -lighting.sunDirection[i];
        inputs.sunIrradiance[i] = lighting.sunRadiance[i];
        inputs.ambient[i] = lighting.skyRadiance[3] > 0 ? 0.f : lighting.skyRadiance[i];
        for (int c = 0; c < 3; ++c)
          inputs.domeTransform[i][c] = lighting.domeTransform[i][c];
      }
      if (lighting.skyRadiance[3] > 0) {
        inputs.environment = lighting.environment;
        inputs.environmentScale = (lighting.skyRadiance[0] + lighting.skyRadiance[1] + lighting.skyRadiance[2]) / 3;
      }
      inputs.scene = lighting.scene;
      inputs.cloudShadow = lighting.cloudShadow;
      std::memcpy(inputs.cloudShadowTransform, lighting.cloudShadowTransform, sizeof(inputs.cloudShadowTransform));
      inputs.cloudShadowSlices = lighting.cloudShadowSlices;
      inputs.upAxis = m_particleUpAxis = lighting.upAxis;
      // The composite's exposure (postfx/shaders/composite.glsl), as the
      // last completed frame measured it.
      const auto &options = m_traceOptions;
      inputs.exposure = options.exposure * (options.autoExposure ? postProcessingStatistics().exposure : 1.f);
      inputs.display[0] |= lighting.skyRadiance[3] > 0 && lighting.environmentSrgb ? 2u : 0u;
    } else {
      // The raster backend: the scene's sun and sky colour, unshadowed and
      // shown without a tonemapper.
      const auto &light = raster.light();
      for (int i = 0; i < 3; ++i) {
        inputs.sunDirection[i] = -light.direction[i];
        inputs.sunIrradiance[i] = light.radiance[i];
        inputs.ambient[i] = raster.skyRadiance()[i];
      }
      inputs.exposure = m_profiles.current().sky.rasterExposure;
    }
    const auto texture = [&raster](uint64_t handle, VkCommandBuffer command) -> VkDescriptorImageInfo {
      const auto it = raster.textures().find(handle);
      if (it == raster.textures().end() || !it->second)
        return {};
      return raster.sampledTexture(raster.defaultMaterial(), it->second, command);
    };
    return m_particles->simulate(buffer, m_particleFrame, inputs, texture, m_renderPass);
  }

  void RemixNativeRuntime::drawParticles(VkCommandBuffer buffer, VkRenderPassBeginInfo &pass) {
    auto &raster = renderer();
    if (!raster.sceneDepth().imageView && raster.wantsSceneDepth()) {
      // The scene's depth stays in the target's depth attachment.
      gpu::GpuScope depthTime(buffer, "Scene depth for soft overlays", m_swapchainExtent);
      vkCmdEndRenderPass(buffer);
      raster.captureSceneDepth(buffer);
      pass.renderPass = m_resumePass;
      vkCmdBeginRenderPass(buffer, &pass, VK_SUBPASS_CONTENTS_INLINE);
    }
    if (m_particlesDrawn)
      m_particles->draw(buffer, m_swapchainExtent, raster.sceneDepth());
    if (m_systemsDrawn)
      m_particleSystems->draw(buffer, m_swapchainExtent, raster.sceneDepth());
  }
} // namespace remix
