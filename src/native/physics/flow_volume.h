#pragma once
#include "scene/physics.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// The simulation's output turned into what the path tracer marches
// (scene::FlowVolume): Flow's exported 8^3 bricks (NvFlowBrickVolume.h, the
// smoke's own shadows already in them) grouped into at most
// scene::flowVolumeSlots boxes, each with a map to its bricks. CPU only.
namespace remix::physics {
  struct FlowVolumeLimits {
    uint32_t maxBoxes = scene::flowVolumeSlots;
    // A box's bricks, empty ones too (its map's words): a group that would
    // stretch a box past this is left out.
    uint32_t maxBoxBricks = 1u << 20;
    scene::FlowEmission emission;
    // The volume's temperatures over the simulation's: where on the emission
    // table's curve they glow (a steady flame is cooler than a blast).
    float temperatureScale = 1;
    // Above 1, only the hottest gas glows at full: licks of flame stand out
    // of the warm gas between them (the temperature, 0..1, to this power).
    float temperatureContrast = 1;
    float metersPerUnit = 1;
  };
  // data: a Flow brick readback; cellSize: world units. False, with nothing
  // in `volume`, for a readback that is cut short or malformed: the volume
  // before it stays.
  bool buildFlowVolume(const uint32_t *data, size_t words, float cellSize, const FlowVolumeLimits &limits,
                       scene::FlowVolume &volume);
} // namespace remix::physics
