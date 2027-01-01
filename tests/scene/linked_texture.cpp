// Linked textures (remix_texture_link_ext.h) without a graphics card: what the
// formats mean, which copies a call makes, and how the scene treats a texture
// whose texels it never sees.
#include "scene/fixtures.h"
#include "scene/linked_texture.h"
#include "scene/opacity.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>

using namespace remix::test;
namespace scene = remix::scene;

namespace {
  void formats() {
    struct Row {
      int format;
      uint32_t block, bytes, stored;
      bool srgb, opaque, twoChannel, hdr;
    };
    // stored: VkFormat numbers.
    const Row rows[] = {
        {REMIXAPI_FORMAT_R8G8B8A8_UNORM, 1, 4, 37, false, false, false, false},
        {REMIXAPI_FORMAT_R8G8B8A8_SRGB, 1, 4, 37, true, false, false, false},
        {REMIXAPI_FORMAT_B8G8R8A8_UNORM, 1, 4, 44, false, false, false, false},
        {REMIXAPI_FORMAT_B8G8R8A8_SRGB, 1, 4, 44, true, false, false, false},
        {REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT, 1, 8, 97, false, false, false, true},
        {REMIXAPI_FORMAT_BC1_RGB_UNORM, 4, 8, 131, false, true, false, false},
        {REMIXAPI_FORMAT_BC1_RGB_SRGB, 4, 8, 131, true, true, false, false},
        {REMIXAPI_FORMAT_BC1_RGBA_UNORM_EXT, 4, 8, 133, false, false, false, false},
        {REMIXAPI_FORMAT_BC1_RGBA_SRGB_EXT, 4, 8, 133, true, false, false, false},
        {REMIXAPI_FORMAT_BC3_UNORM, 4, 16, 137, false, false, false, false},
        {REMIXAPI_FORMAT_BC3_SRGB, 4, 16, 137, true, false, false, false},
        {REMIXAPI_FORMAT_BC4_UNORM_EXT, 4, 8, 139, false, true, false, false},
        {REMIXAPI_FORMAT_BC5_UNORM, 4, 16, 141, false, true, true, false},
        {REMIXAPI_FORMAT_BC6H_UFLOAT_EXT, 4, 16, 143, false, true, false, true},
        {REMIXAPI_FORMAT_BC6H_SFLOAT_EXT, 4, 16, 144, false, true, false, true},
        {REMIXAPI_FORMAT_BC7_UNORM, 4, 16, 145, false, false, false, false},
        {REMIXAPI_FORMAT_BC7_SRGB, 4, 16, 145, true, false, false, false},
    };
    for (const auto &row : rows) {
      scene::LinkFormat f;
      require(scene::linkFormat(remixapi_Format(row.format), f) && f.block == row.block && f.bytes == row.bytes &&
                  f.stored == row.stored && f.srgb == row.srgb && f.opaque == row.opaque &&
                  f.twoChannel == row.twoChannel && f.hdr == row.hdr,
              "A linkable format has the wrong traits");
    }
    scene::LinkFormat f;
    require(!scene::linkFormat(remixapi_Format(0), f), "An unknown format was accepted");
  }

  void copies() {
    scene::LinkFormat bc7;
    require(scene::linkFormat(REMIXAPI_FORMAT_BC7_UNORM, bc7), "BC7");
    // 20 x 12: levels of 5x3, 3x2 (10x6), 2x1 (5x3), 1 (2x1) and 1 (1x1) blocks.
    remixapi_TextureLinkRegionEXT regions[5] = {{0, 0, 0}, {1, 5, 0}, {2, 5, 2}, {3, 7, 2}, {4, 7, 1}};
    remixapi_TextureLinkCopyEXT copy{sizeof(copy), 5, regions, 1, 2, {}};
    std::vector<scene::LinkCopy> out;
    uint64_t bytes = 0;
    auto run = [&](bool all = true, uint32_t surfaceBytes = 16, uint32_t width = 20, uint32_t levels = 5) {
      return scene::linkCopies(bc7, width, 12, levels, 8, 3, surfaceBytes, copy, all, out, bytes);
    };
    require(!run() && out.size() == 5 && bytes == (15 + 6 + 2 + 1 + 1) * 16, "A whole chain of blocks");
    require(out[1].columns == 3 && out[1].rows == 2 && out[1].width == 10 && out[1].height == 6 &&
                out[1].offset == 15 * 16 && out[1].x == 5,
            "Level 1's blocks and size");
    require(out[4].columns == 1 && out[4].width == 1 && out[4].height == 1, "The last level is one block");
    copy.regionCount = 1;
    require(run() && out.empty(), "A new texture with missing levels was accepted");
    require(!run(false) && out.size() == 1, "One level of a texture that exists");
    copy.regionCount = 5;
    require(run(true, 8), "A surface of another texel size was accepted");
    require(run(true, 16, 40), "A level past the surface was accepted");
    require(run(true, 16, 20, 6), "More levels than the size has were accepted");
    regions[3].x = 8;
    require(run(), "A level starting past the surface was accepted");
    regions[3].x = UINT32_MAX;
    require(run(), "An overflowing place was accepted");
    regions[3] = {2, 7, 2};
    require(run(), "A level given twice was accepted");
    regions[3] = {3, 7, 2};
    copy.signalValue = 1;
    require(run(), "Values that do not rise were accepted");
    copy.signalValue = 2;
    require(!run(), "The good call again");
    // Small levels of 4-byte texels start at multiples of 16 bytes.
    scene::LinkFormat rgba;
    scene::linkFormat(REMIXAPI_FORMAT_R8G8B8A8_UNORM, rgba);
    regions[0] = {1, 0, 0}, regions[1] = {0, 0, 0}, copy.regionCount = 2;
    require(!scene::linkCopies(rgba, 2, 2, 2, 8, 3, 4, copy, true, out, bytes) && out[1].offset == 16 && bytes == 32,
            "Aligned starts");
  }

  struct Resources : remix::NativeResources {
    using NativeResources::dataTexturePath;
  };
  void texture() {
    Resources r;
    remixapi_LinkedTextureInfoEXT info{sizeof(info), 0x77, REMIXAPI_FORMAT_BC7_SRGB, 64, 32, 7, 1};
    scene::LinkFormat format;
    require(scene::linkFormat(info.format, format), "BC7 sRGB");
    // (Only the runtime looks inside.)
    const auto owner = std::make_shared<int>(0);
    const std::shared_ptr<scene::LinkedImage> image(owner, reinterpret_cast<scene::LinkedImage *>(owner.get()));
    const float average[4] = {.5f, .25f, std::numeric_limits<float>::quiet_NaN(), .1f};
    remixapi_TextureHandle handle{};
    r.createLinkedTexture(info, format, average, image, handle);
    const auto texture = r.linkedTexture(handle);
    require(texture && texture->linked == image && texture->dynamic && texture->updates && texture->getHash() == 0x77,
            "A linked texture is stored under its hash");
    const auto &p = texture->pixels;
    require(p.width == 64 && p.height == 32 && p.levels() == 7 && p.srgb && !p.isHdr() && !p.hasAlpha,
            "Size and traits");
    require(p.preview == std::vector<uint8_t>({128, 64, 0, 255}), "The average, without a NaN, opaque");
    const auto fingerprint = texture->fingerprint();

    // The same image as values, for a data map named by the hash.
    const auto data = r.dataTexturePath(std::filesystem::path("0x77").c_str());
    require(data && data->linked == image && !data->pixels.srgb && data->dynamic && data->updates == texture->updates,
            "A data view shares the image");

    // Updates through main memory are refused, not written into nothing.
    const uint32_t texel = 0;
    rejected([&] { r.updateTexture(handle, 0, 0, 1, 1, REMIXAPI_FORMAT_R8G8B8A8_UNORM, &texel, 4); });
    const float next[4] = {1, 1, 1, 1};
    r.updateLinkedTexture(*texture, next);
    require(texture->updates->revision == 1 && p.preview[2] == 255 && texture->fingerprint() == fingerprint,
            "An update changes the average and the revision, not the identity");

    // Opaque by the host's word: triangles need no alpha tests. Otherwise they do.
    scene::OpacityCache cache;
    scene::Draw draw;
    draw.doubleSided = true;
    draw.surface = std::make_shared<scene::Surface>();
    draw.surface->vertices = {{{0, 0, 0}, {.1f, .1f}, {1, 1, 1, 1}},
                              {{1, 0, 0}, {.4f, .1f}, {1, 1, 1, 1}},
                              {{0, 1, 0}, {.1f, .4f}, {1, 1, 1, 1}}};
    draw.surface->indices = {0, 1, 2};
    draw.material = std::make_shared<scene::Material>();
    draw.material->compare = 4;
    draw.material->reference = .5f;
    draw.material->texture = texture;
    const std::array<float, 4> uv{1, 1, 0, 0};
    require(cache.opaque(draw, uv), "An opaque linked texture was alpha tested");
    info.opaque = 0, info.hash = 0x78;
    r.createLinkedTexture(info, format, average, image, handle);
    draw.material = std::make_shared<scene::Material>(*draw.material);
    draw.material->texture = r.linkedTexture(handle);
    require(!cache.opaque(draw, uv), "A linked texture with alpha was taken as solid");

    r.destroyTexture(handle);
    require(!r.linkedTexture(handle), "Destroyed");
    info.hash = 0;
    rejected([&] { r.createLinkedTexture(info, format, average, image, handle); });
  }
} // namespace

int main() {
  formats();
  copies();
  texture();
  return 0;
}
