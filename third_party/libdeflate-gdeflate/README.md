# libdeflate (GDeflate)

Unmodified sources from [NVIDIA's libdeflate fork](https://github.com/NVIDIA/libdeflate),
commit `8ba9502fb30d2bf728592d121f0d402e40c8cb05`: the revision Microsoft's
[DirectStorage GDeflate](https://github.com/microsoft/DirectStorage/tree/main/GDeflate)
pins as its `3rdparty/libdeflate` submodule. Used under the MIT license in `COPYING`.
Only the files the GDeflate decoder and encoder include are vendored (`libdeflate.h`,
`common/`, and the listed `lib/` files); `sources.sha256` lists the checksums.

The runtime links the decoder (`gdeflate_decompress.c`, which includes
`deflate_decompress.c`) to read GDeflate data blobs in Remix asset packages
(`src/native/scene/packages.cpp`). The encoder (`gdeflate_compress.c`) is built
only for tests that write packages.
