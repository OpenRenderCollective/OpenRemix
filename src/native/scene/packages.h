#pragma once
#include <remix/remix_usd_ext.h>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace remix::scene {
  remixapi_ErrorCode setTextureReader(const remixapi_TextureReaderEXT *reader);
  uint64_t textureReaderKey();
  uint64_t readHostTexture(const std::filesystem::path &path, uint64_t offset = 0, void *data = nullptr,
                           uint64_t bytes = 0);

  // Remix asset packages (.pkg, .rtxio): the files dxvk-remix reads through RTX IO.
  // A packaged mod ships its textures inside them instead of as loose DDS files;
  // each package names its textures by their paths relative to the folder it sits
  // in (Windows separators, matched without case). A loose file always wins: these
  // are asked only for paths that are not on disk.
  //
  // The package that holds the texture at path: the nearest parent folder with a
  // package naming it, and in a folder the alphabetically last package (dxvk-remix's
  // order). Empty when none does. Folders are scanned once and again when they or
  // their packages change.
  std::filesystem::path packageOf(const std::filesystem::path &path);
  // That texture as a DDS file (DX10 header) that loadTexture decodes, from its
  // largest level whose edges fit maxEdge (0: from level 0) down to the last: only
  // those levels' data blobs are read and inflated (GDeflate, decoded on the CPU).
  // Empty when no package holds it. Throws REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS for
  // a damaged entry and REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE for a kind it cannot
  // read (cube, volume or array textures, unknown formats, scrambled blobs).
  std::vector<uint8_t> readPackaged(const std::filesystem::path &path, uint32_t maxEdge = 0);
} // namespace remix::scene
