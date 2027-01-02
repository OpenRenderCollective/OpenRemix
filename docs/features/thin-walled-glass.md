# Thin-walled glass

A thin-walled translucent material has a thickness. It sets how strongly the
glass tints what is seen through it, and nothing else: a ray goes on right at
the surface. RTX Remix takes a thin wall for such a surface without extent, and
mods made for it choose the thickness for the tint alone, for example 1 on shop
glass with a blind 0.2 behind it. Continued behind that whole thickness, as
through a slab, a ray would never meet the blind.

What this leaves out is the sideways shift of a real pane: about 2 mm at 45
degrees for glass 6 mm thick.

Code: `sheetOrigin` in `pathtrace/shaders/sheet.glsl`.
