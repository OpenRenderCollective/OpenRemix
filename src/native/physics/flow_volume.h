#pragma once
#include "scene/physics.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// The simulation's output turned into what the path tracer marches
// (scene::FlowVolume): Flow's sparse grids, read back as NanoVDB, as 8^3
// leaves (decodeNanoVdb), grouped into at most scene::flowVolumeSlots boxes
// of dense cells (buildFlowVolume). CPU only.
namespace remix::physics {
  // One 8^3 leaf of the grid in index space (x slowest, z fastest, as NanoVDB).
  struct FlowLeaf {
    int32_t origin[3] = {};
    float smoke[512] = {};
    float temperature[512] = {};
  };

  struct FlowLeaves {
    std::vector<FlowLeaf> leaves;
    // Index space to world units: world = (ijk + 0.5) * cellSize + offset.
    float cellSize = 1;
    float offset[3] = {};
  };

  // Merges a NanoVDB grid's leaves into `leaves` (the smoke or the
  // temperature channel: FLOAT or HALF grids). unitsPerWorld: the
  // simulation's units per world unit. False when the buffer is no NanoVDB
  // grid it reads.
  bool decodeNanoVdb(const uint8_t *data, size_t size, bool temperature, float unitsPerWorld, FlowLeaves &leaves);

  struct FlowVolumeLimits {
    uint32_t maxCells = 128 * 128 * 128; // a box's cells, coarsened by 2 until within
    float smokeThreshold = 1e-3f, temperatureThreshold = .02f;
    scene::FlowEmission emission;
    float metersPerUnit = 1;
    // Lighting folded into each cell (lightFlowVolume): the direction to the
    // sun (unit, world), the up axis (the sky's), extinction per metre at
    // smoke density 1.
    float toSun[3] = {0, 0, 1};
    uint32_t upAxis = 2;
    float smokeDensity = 1.5f;
  };
  scene::FlowVolume buildFlowVolume(const FlowLeaves &leaves, const FlowVolumeLimits &limits);
  // Each cell's light (scene::FlowVolume cells' second word): the sun's and
  // the sky's transmittance through the box's smoke (a sweep through its
  // cells from the light's side), and the box's fire's light on it.
  // buildFlowVolume calls it; exposed for tests.
  void lightFlowVolume(scene::FlowVolume &volume, const FlowVolumeLimits &limits);
  // The sweep: optical depth (in density x cells) towards `toLight` of each
  // cell of a dense box of `dims`, x fastest.
  std::vector<float> sweepDepth(const std::vector<float> &density, const uint32_t dims[3], const float toLight[3]);

  uint16_t toHalf(float value);
  float fromHalf(uint16_t value);
} // namespace remix::physics
