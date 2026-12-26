#pragma once
#include "scene/types.h"

namespace remix::scene {
  // Whether light passing the surface's mesh is refracted as by a solid body
  // (a glass ball, a bottle): nearly closed, and not a flat pane. Radius: the
  // farthest vertex from the centre of its bounds, in mesh units. Round: how
  // much it is a ball (1), by how its faces look out from that centre (0: a box).
  struct CausticBody {
    bool solid = false;
    float radius = 0, round = 0;
  };
  // Worked out at the first use of the (immutable) surface and kept with it;
  // safe from several threads.
  CausticBody causticBody(const Surface &surface);
} // namespace remix::scene
