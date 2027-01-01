# Geometry memory

How the path tracer keeps a mesh's vertices and triangles on the card.

## The formats

`src/native/pathtrace/vertex_packing.h` writes them, `shaders/mesh.glsl` reads
them, `tests/pathtrace/geometry_memory.cpp` checks the bounds.

| Part | Format | How exact |
| --- | --- | --- |
| Position | Three 32-bit floats, 12 bytes | The submitted value. Held once: the structures are built from the bytes the shaders read, so neither size nor distance from the mesh's origin costs precision |
| Texture coordinates | Two 32-bit floats, 8 bytes | The submitted value, however often it tiles |
| Normal | Octahedral, 2 x 16 bits | At most 0.00007 radians (0.004 degrees) off; the six axes are exact; "none" (flat shading) stays none |
| Colour | 4 x 8 bits | Exact: games submit 8 bits a channel |
| Triangle corners | 16 bits where the surface has at most 65535 vertices, else 32 | Exact |
| Triangle numbers of partly cut-out surfaces | 16 bits up to 65535 triangles, else 32 | Exact |

A vertex takes 28 bytes instead of 60, a triangle's corners 6 instead of 12
in most meshes. Meshes that change use the same format: writing it is less work
than the copy it replaces, and a change that leaves normals, texture coordinates
and colours alone uploads positions only (`REMIX_DELTA_UPLOADS=0` uploads
everything). Structures without ray tracing hardware are built from 32-bit
corners, and Metal keeps 32-bit lists.

Meshes with the same positions and triangles share them and their structure, and
surfaces of static meshes with the same attributes share those. A mod's part is
a mesh of its own for each material it is used with, so both are common. "The
same" attributes means the same 128 bits of hash and the same size. Metal
shares positions, triangles and structures only.

Bit 0 of a list's address says that its entries have 16 bits.

Structure builds share at most 64 MiB of scratch memory (more only if one mesh
needs it): a level's meshes are built in batches of that size.

## Working memory of a frame

The indirect paths' records (460 bytes a rendered pixel with every queue on) are the
largest buffer after the meshes. The queue of mirror reflections to shade (64 bytes)
is used up before the paths start, and the split primary's results (52 bytes)
are written after they end and read before the front sheets' paths start, so both
lie in the paths' records. They have buffers of their own only while there are no
such records (`rtx.native.pathtrace.wavefrontIndirect` off, or its shaders compiling).
