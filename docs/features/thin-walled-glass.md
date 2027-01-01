# Thin-walled glass

A thin-walled translucent material has a thickness. It sets how strongly the
glass tints what is seen through it, and by default also where a ray goes on
behind it. `rtx.native.pathtrace.thickPanes` chooses that second part:

- **1 (default):** behind the whole thickness, shifted sideways as by a slab of
  glass. True for a pane whose thickness is its real one in world units (a 6 mm
  pane shifts what lies behind it by about 2 mm at 45 degrees). Whatever stands
  nearer behind the pane than its thickness is never met.
- **0:** right at the surface. RTX Remix takes a thin wall for a surface without
  extent, and mods made for it set the thickness for the tint alone: shop glass
  with a thickness of 1 and a blind 0.2 behind it. As a slab such glass hides
  the blind and everything else within that one unit.

Tint and reflections are the same either way.

Code: `sheetOrigin` in `pathtrace/shaders/sheet.glsl`.
