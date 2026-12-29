#pragma once
#include "scene/types.h"

namespace remix::scene {
  // How light passes the surface's mesh as glass. Solid: refracted, as by a
  // body with an inside (a ball, a bottle, a dome whose wall has two sides);
  // small gaps, as where another part covers the wall's rim, do not matter.
  // Sheet: a single layer (or one drawn from both sides) that bends nothing and
  // only reflects. A pane is flat, of either kind; it bends no light together.
  // Radius: the farthest vertex from the centre of its bounds, in mesh units (0:
  // no body). Round: how much it is a ball (1), by how its faces look out from
  // that centre (0: a box).
  struct CausticBody {
    bool solid = false, pane = false;
    float radius = 0, round = 0;
    bool focuses() const { return solid && !pane && radius > 0; }
  };
  // Worked out at the first use of the (immutable) surface and kept with it;
  // safe from several threads.
  CausticBody causticBody(const Surface &surface);
} // namespace remix::scene
