#pragma once
#include "scene/particle_systems.h"
#include <functional>
#include <memory>
#include <vulkan/vulkan.h>

// Particle systems attached to instances (scene/particle_systems.h) on the
// GPU: one pool of particles for all of them, moved and lit in one dispatch,
// sorted far to near and drawn in one indirect draw over the finished picture
// (after upscaling: no motion vectors, no denoising). Their light is the path
// tracer's volumetric cells, so it costs the same however many there are.
// reflect() shows them in shiny surfaces. Needs ray queries (collisions).
namespace remix::particles {
  struct SystemInputs {
    scene::Matrix viewProjection = scene::identity(), view = scene::identity();
    uint32_t upAxis = 2;
    VkAccelerationStructureKHR scene = VK_NULL_HANDLE;
    // The volumetric cells (PathTracer::OverlayLighting), or a null buffer:
    // `ambient` then lights every particle.
    VkBuffer cells = VK_NULL_HANDLE;
    float cellEye[3] = {}, cellUnits = 0;
    uint32_t cellsPerSide = 0, cellLevels = 0;
    uint32_t cellStamps = 0, cellStamp = 0; // to ask for the light around the particles (0: not needed)
    float ambient[3] = {};
    float lightScale = 1;
    float exposure = 1;
    float glowLevel = 0;      // the most a glow shows, in display white (0: no limit)
    uint32_t display[3] = {}; // displayColor's mode, peak and paper white nits (float bits)
    float metersPerUnit = 1;
    bool reflections = false; // fill the grid reflect() reads next frame
  };
  // PathTracer::ReflectionInputs: the denoiser's images (GENERAL layout) of
  // the lit frame whose reflections take the particles.
  struct ReflectionTarget {
    VkExtent2D extent{};
    bool reconstruction = false;
    float hitDistanceScale = 0;
    VkImageView target = VK_NULL_HANDLE, diffuse = VK_NULL_HANDLE, specular = VK_NULL_HANDLE, normal = VK_NULL_HANDLE,
                hitDistance = VK_NULL_HANDLE, depth = VK_NULL_HANDLE, mirrors = VK_NULL_HANDLE;
    bool mirrored = false; // `mirrors` holds this frame's
    scene::Matrix inverseCameraRelative{}, view{};
    float eye[3] = {}, jitter[2] = {};
  };

  class Systems {
  public:
    Systems(VkPhysicalDevice physical, VkDevice device);
    ~Systems(); // the device is idle
    void selectFrame(uint32_t slot);
    // A material's picture, and whether its format is sRGB (its texels are read
    // undecoded either way).
    struct Picture {
      VkDescriptorImageInfo image;
      bool srgb;
    };
    using TextureLookup = std::function<Picture(const std::shared_ptr<scene::Material> &, VkCommandBuffer)>;
    // Outside a render pass; true when draw() has something to draw in `target`.
    bool simulate(VkCommandBuffer command, const scene::ParticleSystemFrame &frame, const SystemInputs &inputs,
                  const TextureLookup &texture, VkRenderPass target);
    void draw(VkCommandBuffer command, VkExtent2D extent, VkDescriptorImageInfo sceneDepth);
    // The particles of the last simulated frame, in this one's reflections;
    // false if it drew none.
    bool reflect(VkCommandBuffer command, const ReflectionTarget &target);
    uint32_t live() const { return m_live; }       // of the last completed frame
    uint32_t dropped() const { return m_dropped; } // past the pool

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m;
    uint32_t m_live = 0, m_dropped = 0;
  };
} // namespace remix::particles
