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
  // Whether what a simulation shows can do with fewer steps: nothing in it is
  // both lively (an explosion's first seconds, a source at work), in the
  // camera's view and within `distance` metres. clip: the camera's world to
  // clip matrix (row vectors); none: everything counts as seen.
  bool flowCalm(const scene::PhysicsFrame &frame, const float *eye, const float *clip, float distance);

  // About how much room the gas off these sources takes, cubic metres: the
  // ground they cover, `spread` metres wider than their spheres (`scale` times
  // the radius they came with), from the lowest to `rise` metres over the highest.
  float flowRoom(const std::vector<scene::VolumeSource> &sources, float metersPerUnit, uint32_t upAxis, float scale,
                 float spread, float rise);
  // The cells for that much room, metres: `finest`, or as much coarser as keeps
  // it within a third of `maxBlocks`, in steps of a quarter, up to 4 times. Those
  // in use (`current`, 0: none) stay until they are too fine, or two steps too coarse.
  float flowCells(float room, float finest, uint32_t maxBlocks, float current);
  // The cells to go on with. Coarser ones start the grid anew, every fire in it
  // with it, so what only passes (a burning thing in flight, a jet of flames)
  // does not bring them: the grid has to have been full for two seconds, which
  // `crowded` counts.
  float flowKeptCells(float wanted, float current, uint32_t blocks, uint32_t maxBlocks, double seconds,
                      double &crowded);

  // The share of its smoke a grid loses a second, `fade` of it when there is
  // room and `crowded` (0 to 1) more. Always under 1: Flow takes that as all of
  // it, in one step.
  float flowFadeShare(float fade, float crowded);

  struct FlowVolumeLimits {
    uint32_t maxBoxes = scene::flowVolumeSlots;
    // A box's bricks, empty ones too (its map's words): a group that would
    // stretch a box past this is left out.
    uint32_t maxBoxBricks = 1u << 20;
    scene::FlowEmission emission;
    // What the export took its temperatures to the power of (its glowContrast):
    // the bricks' cells are still to be.
    float temperatureContrast = 1;
    float metersPerUnit = 1;
  };
  // records: Flow's of a step's bricks (NvFlowBrickRecords_count); cellSize:
  // world units. Fills the volume's boxes, maps and glows; its bricks are the
  // caller's to say. False, with nothing in `volume`, for records that are cut
  // short or of more bricks than their buffer had room for: the volume before
  // it stays.
  bool buildFlowVolume(const uint32_t *records, size_t words, float cellSize, const FlowVolumeLimits &limits,
                       scene::FlowVolume &volume);
  // The records of bricks read back whole (NvFlowBricks_count), as Flow makes
  // them where it is given a buffer.
  std::vector<uint32_t> flowBrickRecords(const uint32_t *bricks, size_t words, float contrast, float glowMaximum);
} // namespace remix::physics
