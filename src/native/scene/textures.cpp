#include "scene/images.h"
#include "scene/resources.h"
#include "scene/validation.h"
#include <remix/remix_native_ext.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace remix {
  using namespace scene;
  using namespace scene::detail;

  namespace scene {
    std::FILE *cutoutTrace() {
      static std::FILE *const file = [] {
        const char *path = std::getenv("REMIX_CUTOUT_TRACE");
        return path && *path ? std::fopen(path, "w") : nullptr;
      }();
      return file;
    }
    bool Texture::cutout() const {
      if (cutoutAlpha)
        return cutoutAlpha == 2;
      // Alpha at most `low` shows nothing, at least `high` covers. A 4x4
      // block wholly between them is soft (glass, smoke, a gradient); a block
      // that reaches either end holds an edge, whose in-between texels are
      // the cutout's filtered outline (thin leaves are mostly outline).
      // (Blocks past the image edge count whole: a rounding of the shares.)
      constexpr uint32_t low = 8, high = 247;
      uint64_t covering = 0, edge = 0, soft = 0;
      const size_t texels = size_t(pixels.width) * pixels.height;
      const uint32_t wide = (pixels.width + 3) / 4, tall = (pixels.height + 3) / 4;
      bool known = false;
      if (dynamic || !texels) {
      } else if (const auto &c = pixels.compressed) {
        if (c->cutoutAlpha && !cutoutTrace()) {
          cutoutAlpha = c->cutoutAlpha;
          return cutoutAlpha == 2;
        }
        if (!c->hasAlpha) {
          // Every texel is opaque.
          known = true;
          covering = texels;
        } else if (c->cutoutAlpha && !c->alphaLevelsBuilt) {
          // Already classified in compressTexture without retaining alphaBlocks/alphaLevels.
          cutoutAlpha = c->cutoutAlpha;
          if (auto *trace = cutoutTrace()) {
            std::fprintf(trace, "texture %016llx %ux%u compressed: %s (precomputed)\n",
                         static_cast<unsigned long long>(getHash()), pixels.width, pixels.height,
                         cutoutAlpha == 2 ? "cutout" : "not a cutout");
            std::fflush(trace);
          }
          return cutoutAlpha == 2;
        } else if (c->alphaBlocks.size() == size_t(wide) * tall && c->alphaLevels.size() == c->alphaBlocks.size()) {
          known = true;
          for (size_t block = 0; block < c->alphaBlocks.size(); ++block) {
            const auto range = c->alphaBlocks[block];
            if (range[1] <= low)
              continue;
            if (range[0] >= high)
              covering += 16;
            else if (range[0] > low && range[1] < high)
              soft += 16;
            else
              // Its texels by their two-bit level, taken as covering or
              // showing nothing only where the block's range reaches there.
              for (uint32_t texel = 0; texel < 16; ++texel) {
                const uint32_t level = (c->alphaLevels[block] >> (2 * texel)) & 3u;
                if (level == 3 && range[1] >= high)
                  ++covering;
                else if (!(level == 0 && range[0] <= low))
                  ++edge;
              }
          }
        }
      } else if (!pixels.mips.empty() && pixels.mips[0].size() == texels * 4) {
        known = true;
        const uint8_t *alpha = pixels.mips[0].data() + 3;
        for (uint32_t by = 0; by < tall; ++by)
          for (uint32_t bx = 0; bx < wide; ++bx) {
            uint32_t minimum = 255, maximum = 0, full = 0, between = 0;
            for (uint32_t y = by * 4; y < std::min(by * 4 + 4, pixels.height); ++y)
              for (uint32_t x = bx * 4; x < std::min(bx * 4 + 4, pixels.width); ++x) {
                const uint32_t a = alpha[(size_t(y) * pixels.width + x) * 4];
                minimum = std::min(minimum, a);
                maximum = std::max(maximum, a);
                full += a >= high;
                between += a > low && a < high;
              }
            covering += full;
            (minimum > low && maximum < high ? soft : edge) += between;
          }
      }
      // At least a hundredth of the texture covers and as much shows nothing
      // (a texture without holes says nothing of its draw's coverage: glass
      // whose translucency is the draw's own), and of what shows at all no
      // more than a fifth is soft.
      const uint64_t nothing = texels - std::min<uint64_t>(texels, covering + edge + soft);
      const bool yes = known && covering * 100 >= texels && nothing * 100 >= texels && soft * 4 <= covering + edge;
      if (auto *trace = cutoutTrace()) {
        std::fprintf(trace,
                     "texture %016llx %ux%u %s: %s | known %d covering %.1f%% edge %.1f%% soft %.1f%% nothing %.1f%%\n",
                     static_cast<unsigned long long>(getHash()), pixels.width, pixels.height,
                     dynamic ? "dynamic" : pixels.compressed ? "compressed" : "decoded", yes ? "cutout" : "not a cutout",
                     int(known), texels ? 100. * covering / texels : 0., texels ? 100. * edge / texels : 0.,
                     texels ? 100. * soft / texels : 0., texels ? 100. * nothing / texels : 0.);
        std::fflush(trace);
      }
      cutoutAlpha = yes ? 2 : 1;
      return yes;
    }
    uint64_t Texture::fingerprint() const {
      if (!contentHash) {
        uint64_t hash = 1469598103934665603ull;
        auto append = [&](const void *data, size_t size) { hash = hashBytes(data, size, hash); };
        append(&pixels.width, 4);
        append(&pixels.height, 4);
        append(&pixels.srgb, sizeof(bool));
        append(&pixels.twoChannel, sizeof(bool));
        // The texels with the bulk hash: this runs where the texture is first
        // used, on the render thread, and a byte at a time took 6.5 ms for a
        // 2048x1024 texture (a sky dome the host replaces as its sky changes).
        for (const auto &mip : pixels.mips)
          hash = fastHash(mip.data(), mip.size(), hash);
        for (const auto &mip : pixels.hdrMips)
          hash = fastHash(mip.data(), mip.size() * sizeof(float), hash);
        if (pixels.compressed)
          append(&pixels.compressed->hash, sizeof(pixels.compressed->hash));
        contentHash = hash ? hash : 1;
      }
      return contentHash;
    }
  } // namespace scene

  std::shared_ptr<Texture> NativeResources::texturePath(remixapi_Path path) {
    if (!m_white) {
      auto white = std::make_shared<Texture>();
      white->pixels = {1, 1, true, {{255, 255, 255, 255}}};
      white->hash = white->fingerprint();
      m_white = std::move(white);
    }
    if (!path || !*path) {
      return m_white;
    }
    const std::filesystem::path name(path);
    const auto text = name.u8string();
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
      uint64_t hash = 0;
      if (text.size() > 18) {
        throw invalid;
      }
      for (size_t i = 2; i < text.size(); ++i) {
        const auto c = text[i];
        unsigned digit = c >= '0' && c <= '9'   ? c - '0'
                         : c >= 'a' && c <= 'f' ? c - 'a' + 10
                         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                : 16;
        if (digit > 15) {
          throw invalid;
        }
        hash = hash * 16 + digit;
      }
      auto it = m_textures.find(hash);
      if (it == m_textures.end()) {
        throw invalid;
      }
      return it->second;
    }
    const auto normalized = std::filesystem::absolute(name).lexically_normal();
    if (auto it = m_paths.find(normalized); it != m_paths.end()) {
      if (auto existing = it->second.lock()) {
        return existing;
      }
    }
    auto texture = std::make_shared<Texture>();
    texture->pixels = loadTexture(normalized);
    generateMips(texture->pixels);
    texture->hash = texture->fingerprint();
    (void)texture->cutout();
    texture->cpuBytesCached.store(texture->pixels.cpuBytes(), std::memory_order_relaxed);
    m_paths[normalized] = texture;
    return texture;
  }

  std::shared_ptr<Texture> NativeResources::dataTexturePath(remixapi_Path path) {
    if (!path || !*path)
      return {};
    auto source = texturePath(path);
    if (!source->pixels.srgb)
      return source;
    if (auto linear = source->linear.lock())
      return linear;
    auto linear = std::make_shared<Texture>();
    {
      std::lock_guard lock(uncompressedPixelsMutex());
      if (source->pixels.compressed || !source->pixels.released) {
        linear->pixels = source->pixels;
      } else {
        // Source already released its CPU mips after GPU upload: share the
        // GPU image through encodedSource without deep-copying empty mips.
        linear->pixels.width = source->pixels.width;
        linear->pixels.height = source->pixels.height;
        linear->pixels.twoChannel = source->pixels.twoChannel;
        linear->pixels.mipLevels = source->pixels.levels();
        linear->pixels.hdr = source->pixels.isHdr();
        linear->pixels.released = true;
        linear->pixels.hasAlpha = source->pixels.hasAlpha;
        linear->pixels.previewWidth = source->pixels.previewWidth;
        linear->pixels.previewHeight = source->pixels.previewHeight;
        linear->pixels.preview = source->pixels.preview;
        linear->pixels.hdrPreview = source->pixels.hdrPreview;
        linear->pixels.alphaTexels = source->pixels.alphaTexels;
      }
    }
    linear->pixels.srgb = false; // Data maps store values, not sRGB colors.
    linear->encodedSource = source;
    linear->hash = source->hash;
    if (source->linked) { // the same image, read as values
      linear->linked = source->linked;
      linear->linkedFormat = source->linkedFormat;
      linear->dynamic = true;
      linear->updates = source->updates;
    }
    if (linear->pixels.released)
      linear->contentHash = hashBytes(&linear->pixels.srgb, sizeof(bool), source->fingerprint()) | 1;
    linear->cutoutAlpha = source->cutoutAlpha;
    linear->zeroRgbCache = source->zeroRgbCache;
    linear->cpuBytesCached.store(linear->pixels.cpuBytes(), std::memory_order_relaxed);
    source->linear = linear;
    return linear;
  }

  std::shared_ptr<Material> NativeResources::samplerMaterial(const std::shared_ptr<Texture> &texture, uint8_t filter,
                                                             uint8_t wrap) {
    // Kept (not only while drawn): a draw list rebuilt every frame finds the
    // same material, whose sampler and descriptors backends keep by it.
    auto &entry = m_samplerMaterials[{texture.get(), uint32_t(filter) | uint32_t(wrap) << 8}];
    if (entry && entry->texture == texture)
      return entry;
    entry = std::make_shared<Material>();
    entry->texture = texture;
    entry->sourceHash = texture->getHash();
    entry->filter = filter;
    entry->wrapU = entry->wrapV = wrap;
    auto material = entry;
    // Ones nothing else holds go once there are many.
    if (m_samplerMaterials.size() > 64)
      for (auto it = m_samplerMaterials.begin(); it != m_samplerMaterials.end();)
        it = it->second.use_count() == 1 ? m_samplerMaterials.erase(it) : std::next(it);
    return material;
  }

  namespace {
    // A dynamic texture's fingerprint: its identity, never its contents
    // (fingerprint() returns it as it is).
    uint64_t dynamicIdentity() {
      static std::atomic<uint64_t> serial{0};
      const uint64_t identity[] = {0x64796e616d696374ull, serial.fetch_add(1) + 1};
      return hashBytes(identity, sizeof(identity)) | 1;
    }
    // A linked texture as the processor knows it: one texel of its average.
    void linkedPreview(Pixels &p, const float average[4]) {
      const float color[4] = {average[0], average[1], average[2], p.hasAlpha ? average[3] : 1.f};
      p.previewWidth = p.previewHeight = 1;
      p.preview.resize(4);
      p.hdrPreview.resize(p.hdr ? 4 : 0);
      for (unsigned i = 0; i < 4; ++i) {
        const float value = std::isfinite(color[i]) ? std::max(color[i], 0.f) : 0.f;
        p.preview[i] = uint8_t(std::min(value, 1.f) * 255 + .5f);
        if (p.hdr)
          p.hdrPreview[i] = value;
      }
    }
    // remixapi_TextureInfoDynamicEXT, validated. withMips: generated mips were
    // asked for (remixapi_TextureInfoGenerateMipsEXT), made again from every
    // update (small animated maps; a large render target leaves them out).
    bool dynamicTexture(const remixapi_TextureInfo &info, bool &withMips) {
      const auto *dynamic = static_cast<const remixapi_TextureInfoDynamicEXT *>(
          extension(info.pNext, REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT));
      if (!dynamic || !dynamic->dynamic)
        return false;
      const auto *mips = static_cast<const remixapi_TextureInfoGenerateMipsEXT *>(
          extension(info.pNext, REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT));
      withMips = mips && mips->generate;
      if (dynamic->dynamic > 1 || info.mipLevels != 1 || (withMips && isFloatFormat(info.format)) ||
          (info.format != REMIXAPI_FORMAT_R8G8B8A8_UNORM && info.format != REMIXAPI_FORMAT_R8G8B8A8_SRGB &&
           info.format != REMIXAPI_FORMAT_B8G8R8A8_UNORM && info.format != REMIXAPI_FORMAT_B8G8R8A8_SRGB &&
           !isFloatFormat(info.format)))
        throw invalid;
      return true;
    }
  } // namespace

  void NativeResources::createTexture(const remixapi_TextureInfo &info, remixapi_TextureHandle &handle) {
    if (!info.hash) {
      throw invalid;
    }
    bool withMips = false;
    if (dynamicTexture(info, withMips)) {
      auto pixels = decodeTexture(info);
      // Float ones keep their texels in hdrMips[0] (mips[0] is its 8-bit preview).
      if (pixels.mips.size() != 1 || pixels.hdrMips.size() != (isFloatFormat(info.format) ? 1u : 0u) ||
          pixels.compressed || pixels.mips[0].size() != size_t(pixels.width) * pixels.height * 4)
        throw invalid;
      if (withMips)
        generateMips(pixels);
      auto texture = std::make_shared<Texture>();
      texture->pixels = std::move(pixels);
      texture->dynamic = true;
      texture->updates = std::make_shared<TextureUpdates>();
      texture->contentHash = dynamicIdentity();
      texture->hash = info.hash;
      texture->cpuBytesCached.store(texture->pixels.cpuBytes(), std::memory_order_relaxed);
      m_textures[info.hash] = std::move(texture);
      textureCounters.texturesCreated.fetch_add(1, std::memory_order_relaxed);
      handle = reinterpret_cast<remixapi_TextureHandle>(uintptr_t(info.hash));
      return;
    }
    const auto *mips = static_cast<const remixapi_TextureInfoGenerateMipsEXT *>(
        extension(info.pNext, REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT));
    const bool generate = mips && mips->generate && info.mipLevels <= 1;
    // A requested chain is built from decoded texels, so such BC data is not kept compressed.
    if (!generate && keepCompressedTextures() && isBlockCompressed(info.format)) {
      storeTexture(info.hash, compressTexture(info), handle);
      return;
    }
    auto pixels = decodeTexture(info);
    if (generate)
      generateMips(pixels);
    storeTexture(info.hash, std::move(pixels), handle);
  }

  void NativeResources::createTexture(const remixapi_TextureInfo &info, scene::Pixels &&pixels,
                                      remixapi_TextureHandle &handle) {
    if (!info.hash) {
      throw invalid;
    }
    storeTexture(info.hash, std::move(pixels), handle);
  }

  void NativeResources::storeTexture(uint64_t hash, scene::Pixels &&pixels, remixapi_TextureHandle &handle) {
    auto texture = std::make_shared<Texture>();
    texture->pixels = std::move(pixels);
    texture->hash = hash;
    // Precompute immutable fingerprint & cutout before publishing so later
    // resubmissions never touch mips that the render thread may have released.
    const uint64_t fp = texture->fingerprint();
    (void)texture->cutout();
    texture->cpuBytesCached.store(texture->pixels.cpuBytes(), std::memory_order_relaxed);
    // Identical compressed resubmissions keep their uploaded image. The block
    // hash stands in for the released payload.
    auto sameCompressed = [](const Pixels &a, const Pixels &b) {
      if (!a.compressed || !b.compressed)
        return !a.compressed && !b.compressed;
      return a.compressed->format == b.compressed->format && a.compressed->levels == b.compressed->levels &&
             a.compressed->hash == b.compressed->hash;
    };
    // (A dynamic texture's pixels change under its lock: it is always replaced.)
    auto previous = m_textures.find(hash);
    if (previous == m_textures.end() || previous->second->dynamic ||
        previous->second->pixels.width != texture->pixels.width ||
        previous->second->pixels.height != texture->pixels.height ||
        previous->second->pixels.srgb != texture->pixels.srgb ||
        previous->second->pixels.twoChannel != texture->pixels.twoChannel ||
        previous->second->pixels.levels() != texture->pixels.levels() ||
        previous->second->pixels.isHdr() != texture->pixels.isHdr() ||
        previous->second->fingerprint() != fp ||
        !sameCompressed(previous->second->pixels, texture->pixels)) {
      m_textures[hash] = std::move(texture);
      textureCounters.texturesCreated.fetch_add(1, std::memory_order_relaxed);
    } else {
      previous->second->hash = hash;
    }
    handle = reinterpret_cast<remixapi_TextureHandle>(uintptr_t(hash));
  }

  void NativeResources::createLinkedTexture(const remixapi_LinkedTextureInfoEXT &info, const LinkFormat &format,
                                            const float average[4], std::shared_ptr<LinkedImage> image,
                                            remixapi_TextureHandle &handle) {
    if (!info.hash || !image)
      throw invalid;
    auto texture = std::make_shared<Texture>();
    auto &p = texture->pixels;
    p.width = info.width;
    p.height = info.height;
    p.srgb = format.srgb;
    p.twoChannel = format.twoChannel;
    p.mipLevels = info.mipLevels;
    p.hdr = format.hdr;
    p.released = true;
    p.hasAlpha = !format.opaque && !info.opaque;
    linkedPreview(p, average);
    texture->linked = std::move(image);
    texture->linkedFormat = uint32_t(info.format);
    texture->dynamic = true;
    texture->updates = std::make_shared<TextureUpdates>();
    texture->contentHash = dynamicIdentity();
    texture->hash = info.hash;
    texture->cpuBytesCached.store(p.cpuBytes(), std::memory_order_relaxed);
    m_textures[info.hash] = std::move(texture);
    textureCounters.texturesCreated.fetch_add(1, std::memory_order_relaxed);
    handle = reinterpret_cast<remixapi_TextureHandle>(uintptr_t(info.hash));
  }

  std::shared_ptr<Texture> NativeResources::linkedTexture(remixapi_TextureHandle handle) const {
    const auto it = m_textures.find(key(handle));
    return it != m_textures.end() && it->second->linked ? it->second : nullptr;
  }

  void NativeResources::updateLinkedTexture(Texture &texture, const float average[4]) {
    textureCounters.updateCalls.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard lock(texture.updates->lock);
      linkedPreview(texture.pixels, average);
      ++texture.updates->revision;
    }
    textureCounters.updates.fetch_add(1, std::memory_order_relaxed);
  }

  void NativeResources::updateTexture(remixapi_TextureHandle handle, uint32_t x, uint32_t y, uint32_t width,
                                      uint32_t height, remixapi_Format format, const void *pixels, uint32_t rowPitch) {
    textureCounters.updateCalls.fetch_add(1, std::memory_order_relaxed);
    CounterTicks time{textureCounters.updateTicks};
    const bool bgra = format == REMIXAPI_FORMAT_B8G8R8A8_UNORM || format == REMIXAPI_FORMAT_B8G8R8A8_SRGB;
    const bool half = format == REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT;
    const bool hdr = isFloatFormat(format);
    // Source and stored bytes a texel (a float texture stores RGBA32F).
    const uint32_t sourceTexel = half ? 8 : hdr ? 16 : 4, texel = hdr ? 16 : 4;
    if (!width || !height || !pixels || uint64_t(rowPitch) < uint64_t(width) * sourceTexel ||
        (!bgra && !hdr && format != REMIXAPI_FORMAT_R8G8B8A8_UNORM && format != REMIXAPI_FORMAT_R8G8B8A8_SRGB))
      throw invalid;
    const auto it = m_textures.find(key(handle));
    if (it == m_textures.end() || !it->second->dynamic || it->second->linked ||
        it->second->pixels.hdrMips.empty() != !hdr)
      throw invalid;
    auto &texture = *it->second;
    auto &p = texture.pixels;
    if (uint64_t(x) + width > p.width || uint64_t(y) + height > p.height)
      throw invalid;
    // Rows that differ, and the columns they differ in. Only this thread
    // writes the texels, so they are compared without the lock; the lock
    // (shared with the upload and the emission estimates) covers the copy.
    const size_t bytes = size_t(width) * texel;
    const auto *source = static_cast<const uint8_t *>(pixels);
    uint8_t *const texels = hdr ? reinterpret_cast<uint8_t *>(p.hdrMips[0].data()) : p.mips[0].data();
    std::vector<uint8_t> converted;
    if (bgra || hdr)
      converted.resize(bytes);
    auto row = [&](uint32_t r) {
      const uint8_t *from = source + size_t(r) * rowPitch;
      if (hdr) {
        auto *to = reinterpret_cast<float *>(converted.data());
        for (size_t i = 0; i < size_t(width) * 4; ++i) {
          float value;
          if (half) {
            uint16_t bits;
            std::memcpy(&bits, from + i * 2, 2);
            value = halfToFloat(bits);
          } else {
            std::memcpy(&value, from + i * 4, 4);
            if (!std::isfinite(value))
              value = 0;
          }
          to[i] = value;
        }
        return static_cast<const uint8_t *>(converted.data());
      }
      if (!bgra)
        return from;
      for (size_t i = 0; i < bytes; i += 4) {
        converted[i] = from[i + 2];
        converted[i + 1] = from[i + 1];
        converted[i + 2] = from[i];
        converted[i + 3] = from[i + 3];
      }
      return static_cast<const uint8_t *>(converted.data());
    };
    auto stored = [&](uint32_t r) { return texels + (size_t(y + r) * p.width + x) * texel; };
    uint32_t first = 0, last = height;
    while (first < height && std::memcmp(stored(first), row(first), bytes) == 0)
      ++first;
    if (first == height)
      return;
    while (last > first + 1 && std::memcmp(stored(last - 1), row(last - 1), bytes) == 0)
      --last;
    uint32_t x0 = width, x1 = 0;
    auto &updates = *texture.updates;
    {
      std::lock_guard lock(updates.lock);
      for (uint32_t r = first; r < last; ++r) {
        const uint8_t *from = row(r);
        uint8_t *to = stored(r);
        size_t begin = 0, end = bytes;
        while (begin < end && to[begin] == from[begin])
          ++begin;
        if (begin == end)
          continue;
        while (to[end - 1] == from[end - 1])
          --end;
        std::memcpy(to + begin, from + begin, end - begin);
        const uint32_t c0 = uint32_t(begin / texel), c1 = uint32_t((end + texel - 1) / texel);
        x0 = std::min(x0, c0);
        x1 = std::max(x1, c1);
        if (hdr) { // the 8-bit preview the CPU consumers read
          const float *values = p.hdrMips[0].data() + (size_t(y + r) * p.width + x) * 4;
          uint8_t *preview = p.mips[0].data() + (size_t(y + r) * p.width + x) * 4;
          for (size_t i = size_t(c0) * 4; i < size_t(c1) * 4; ++i)
            preview[i] = uint8_t(std::clamp(values[i], 0.f, 1.f) * 255);
        }
      }
      // Generated mips are made again where level 0 changed; the region
      // stays level 0's (each level uploads its part of it).
      if (x1 <= x0)
        return; // the rows differed in nothing after all
      const uint32_t region[4] = {x + x0, y + first, x + x1, y + last};
      updateMips(p, region[0], region[1], region[2], region[3]);
      if (updates.dirty[2] <= updates.dirty[0] || updates.dirty[3] <= updates.dirty[1]) {
        std::copy_n(region, 4, updates.dirty);
      } else {
        updates.dirty[0] = std::min(updates.dirty[0], region[0]);
        updates.dirty[1] = std::min(updates.dirty[1], region[1]);
        updates.dirty[2] = std::max(updates.dirty[2], region[2]);
        updates.dirty[3] = std::max(updates.dirty[3], region[3]);
      }
      ++updates.revision;
    }
    textureCounters.updates.fetch_add(1, std::memory_order_relaxed);
    textureCounters.updateBytes.fetch_add(uint64_t(last - first) * (x1 - x0) * texel, std::memory_order_relaxed);
  }

  void NativeResources::destroyTexture(remixapi_TextureHandle handle) {
    textureCounters.texturesDestroyed.fetch_add(m_textures.erase(key(handle)), std::memory_order_relaxed);
  }
} // namespace remix
