#pragma once
#include "scene/types.h"
#include <remix/remix_native_ext.h>
#include <remix/remix_texture_link_ext.h>

#include <algorithm>
#include <cstdint>
#include <vector>

// What a linked texture's formats and copies mean (remix_texture_link_ext.h),
// apart from any graphics API.
namespace remix::scene {
  struct LinkFormat {
    uint32_t block = 1; // texels a side
    uint32_t bytes = 4; // a texel or block
    bool srgb = false, opaque = false, twoChannel = false, hdr = false;
    // The image's VkFormat: encoded sRGB texels are stored as they are and
    // decoded by the shaders.
    uint32_t stored = 0;
  };
  inline bool linkFormatOf(remixapi_Format format, LinkFormat &out) {
    out = {};
    switch (uint32_t(format)) {
    case REMIXAPI_FORMAT_R8G8B8A8_SRGB:
    case REMIXAPI_FORMAT_B8G8R8A8_SRGB:
      out.srgb = true;
      return true;
    case REMIXAPI_FORMAT_R8G8B8A8_UNORM:
    case REMIXAPI_FORMAT_B8G8R8A8_UNORM:
      return true;
    case uint32_t(REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT):
      out.bytes = 8;
      out.hdr = true;
      return true;
    case REMIXAPI_FORMAT_BC1_RGB_SRGB:
    case uint32_t(REMIXAPI_FORMAT_BC1_RGBA_SRGB_EXT):
    case REMIXAPI_FORMAT_BC1_RGB_UNORM:
    case uint32_t(REMIXAPI_FORMAT_BC1_RGBA_UNORM_EXT):
      out = {4, 8, format == REMIXAPI_FORMAT_BC1_RGB_SRGB || format == REMIXAPI_FORMAT_BC1_RGBA_SRGB_EXT,
             format == REMIXAPI_FORMAT_BC1_RGB_SRGB || format == REMIXAPI_FORMAT_BC1_RGB_UNORM};
      return true;
    case uint32_t(REMIXAPI_FORMAT_BC4_UNORM_EXT):
      out = {4, 8, false, true};
      return true;
    case REMIXAPI_FORMAT_BC3_SRGB:
    case REMIXAPI_FORMAT_BC3_UNORM:
      out = {4, 16, format == REMIXAPI_FORMAT_BC3_SRGB};
      return true;
    case REMIXAPI_FORMAT_BC5_UNORM:
      out = {4, 16, false, true, true};
      return true;
    case uint32_t(REMIXAPI_FORMAT_BC6H_UFLOAT_EXT):
    case uint32_t(REMIXAPI_FORMAT_BC6H_SFLOAT_EXT):
      out = {4, 16, false, true, false, true};
      return true;
    case REMIXAPI_FORMAT_BC7_SRGB:
    case REMIXAPI_FORMAT_BC7_UNORM:
      out = {4, 16, format == REMIXAPI_FORMAT_BC7_SRGB};
      return true;
    default:
      return false;
    }
  }
  inline bool linkFormat(remixapi_Format format, LinkFormat &out) {
    if (!linkFormatOf(format, out))
      return false;
    switch (uint32_t(format)) {
    case REMIXAPI_FORMAT_R8G8B8A8_SRGB:
      out.stored = 37; // VK_FORMAT_R8G8B8A8_UNORM
      break;
    case REMIXAPI_FORMAT_B8G8R8A8_SRGB:
      out.stored = 44; // VK_FORMAT_B8G8R8A8_UNORM
      break;
    // (The API's own numbers for these three are not Vulkan's.)
    case REMIXAPI_FORMAT_BC3_SRGB:
    case REMIXAPI_FORMAT_BC3_UNORM:
      out.stored = 137; // VK_FORMAT_BC3_UNORM_BLOCK
      break;
    case uint32_t(REMIXAPI_FORMAT_BC4_UNORM_EXT):
      out.stored = 139; // VK_FORMAT_BC4_UNORM_BLOCK
      break;
    case REMIXAPI_FORMAT_BC5_UNORM:
      out.stored = 141; // VK_FORMAT_BC5_UNORM_BLOCK
      break;
    default: // the others are, and each sRGB one follows its UNORM one
      out.stored = uint32_t(format) - (out.srgb ? 1 : 0);
    }
    return true;
  }
  // Bytes a texel of a link's surface; 0: no such surface format.
  inline uint32_t linkSurfaceBytes(uint32_t format) {
    switch (format) {
    case REMIXAPI_TEXTURE_LINK_R32G32B32A32_UINT_EXT:
      return 16;
    case REMIXAPI_TEXTURE_LINK_R16G16B16A16_FLOAT_EXT:
    case REMIXAPI_TEXTURE_LINK_R16G16B16A16_UINT_EXT:
      return 8;
    case REMIXAPI_TEXTURE_LINK_R8G8B8A8_UNORM_EXT:
    case REMIXAPI_TEXTURE_LINK_B8G8R8A8_UNORM_EXT:
      return 4;
    default:
      return 0;
    }
  }
  // One level: columns x rows texels at (x, y) of the surface become the
  // level's width x height texels, through `offset` of a buffer between them.
  struct LinkCopy {
    uint32_t level, x, y, columns, rows, width, height;
    uint64_t offset;
  };
  // The copies of a call, or why it cannot be (nothing is returned then).
  // all: the call makes the texture, so every level comes once.
  inline const char *linkCopies(const LinkFormat &format, uint32_t width, uint32_t height, uint32_t levels,
                                uint32_t surfaceWidth, uint32_t surfaceHeight, uint32_t surfaceBytes,
                                const remixapi_TextureLinkCopyEXT &copy, bool all, std::vector<LinkCopy> &out,
                                uint64_t &bytes) {
    out.clear();
    bytes = 0;
    uint32_t available = 0;
    for (auto size = std::max(width, height); size; size >>= 1)
      ++available;
    if (!width || !height || !levels || levels > available)
      return "the texture's size or mip count";
    if (surfaceBytes != format.bytes)
      return "the surface's format does not hold this texture's texels";
    if (!copy.regions || !copy.regionCount || copy.regionCount > levels || (all && copy.regionCount != levels))
      return "the number of mip levels copied";
    if (copy.signalValue <= copy.waitValue)
      return "the fence values do not rise";
    uint32_t seen = 0; // levels are at most 32
    std::vector<LinkCopy> copies;
    for (uint32_t i = 0; i < copy.regionCount; ++i) {
      const auto &r = copy.regions[i];
      if (r.mipLevel >= levels || (seen & 1u << r.mipLevel))
        return "a mip level that does not exist or comes twice";
      seen |= 1u << r.mipLevel;
      const uint32_t w = std::max(1u, width >> r.mipLevel), h = std::max(1u, height >> r.mipLevel);
      const uint32_t columns = (w + format.block - 1) / format.block, rows = (h + format.block - 1) / format.block;
      if (r.x > surfaceWidth || r.y > surfaceHeight || columns > surfaceWidth - r.x || rows > surfaceHeight - r.y)
        return "a mip level reaches past the surface";
      bytes = (bytes + 15) & ~uint64_t(15); // a copy starts at a whole texel of any format
      copies.push_back({r.mipLevel, r.x, r.y, columns, rows, w, h, bytes});
      bytes += uint64_t(columns) * rows * format.bytes;
    }
    out = std::move(copies);
    return nullptr;
  }
} // namespace remix::scene
