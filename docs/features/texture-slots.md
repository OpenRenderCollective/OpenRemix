# Texture slots

The path tracer reads every texture of a frame from one table. The device
decides how many slots the table has (`src/native/pathtrace/texture_slots.h`):

| | Slots |
| --- | --- |
| Vulkan | 16,384, or what the device's descriptor limits leave, never under 4,096 |
| Metal | 4,096 |

64 slots are kept for what is not a material's texture: the dome or sky, the
cloud shadow, light cookies, cut coverage and the host's paint. A texture takes
one slot for each use with its own sampler: a colour texture per material, a
map (normal, roughness and so on) per texture and sampler settings.

Slots a frame does not use are left unwritten where the device supports
`descriptorBindingPartiallyBound`; elsewhere they repeat the first texture.

## When a scene has more

The frame is traced all the same. Slots are given in draw order, the static
scene first. What comes after the last one is left out:

| Left out | What shows |
| --- | --- |
| Colour texture | white, times the material's colour |
| Normal, roughness, metalness and the other maps | as if the material had none |
| Emission texture | the surface does not glow |
| Light cookie | the light without it |
| Dome texture | the dome's plain colour |

A line in the log says how many textures were left out and how many slots there
are, each time the number grows:

```
Path tracer: 120 textures do not fit the 16320 texture slots and are left out
```
