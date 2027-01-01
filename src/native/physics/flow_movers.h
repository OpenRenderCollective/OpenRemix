#pragma once
#include "physics/flow_scene.h"
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// What moves through the smoke pushes it: the scene's things as a few balls
// each, and how fast each ball goes, from where it was the frame before
// (runtime/physics.cpp). World units. CPU only.
namespace remix::physics {
  // A mesh as balls: along its longest side, or one for each bone that moves
  // enough of it.
  struct MoverBody {
    struct Ball {
      float centre[3] = {}, radius = 0; // the mesh's own space (its bind pose)
      uint32_t bone = 0;
    };
    std::vector<Ball> balls;
    bool skinned = false;
  };
  MoverBody rigidBody(const FlowBounds &bounds);
  // weights and bones: `per` for each vertex, whose positions lie `stride`
  // floats apart.
  MoverBody skinnedBody(const float *positions, size_t stride, size_t vertices, const float *weights,
                        const uint32_t *bones, uint32_t per);

  struct MovingBall {
    float position[3] = {}, velocity[3] = {}, radius = 0; // units, units/s
  };
  class FlowMovers {
  public:
    // A frame `seconds` after the last one.
    void begin(double seconds, float metersPerUnit);
    // Something in this frame's scene, the same `key` in each: `bones`
    // (matrices, for a skinned body) or `model` place it.
    void add(uint64_t key, const MoverBody &body, const float *model, const float *bones, size_t boneCount);
    // A ball by itself (the player).
    void add(uint64_t key, const float (&position)[3], float radius);
    // This frame's, the ones that matter most first, at most `most`; what was
    // not in it is forgotten.
    std::vector<MovingBall> end(size_t most);

  private:
    struct Track {
      std::vector<MovingBall> balls;
      uint64_t frame = 0;
    };
    void move(Track &track, bool known, size_t index, const float (&position)[3], float radius);
    std::unordered_map<uint64_t, Track> m_tracks;
    std::vector<MovingBall> m_moving;
    uint64_t m_frame = 0;
    float m_seconds = 0, m_metres = 1;
  };

  // Where something went through the smoke lately. A game's sprites know
  // nothing of it: their sources would fill its way again at once, so they
  // hold back there and come again little by little.
  class FlowWakes {
  public:
    void step(double seconds, float metersPerUnit);
    void add(const float (&position)[3], const float (&velocity)[3], float radius);
    // How much of a source is left, 0..1 (its sphere, world units).
    float left(const float (&position)[3], float radius) const;
    // How stirred the smoke is as a whole, 0..1.
    float stirred() const;

  private:
    struct Wake {
      float position[3] = {}, radius = 0, strength = 0;
      double age = 0;
      float now() const;
    };
    std::vector<Wake> m_wakes;
    float m_metres = 1;
  };
} // namespace remix::physics
