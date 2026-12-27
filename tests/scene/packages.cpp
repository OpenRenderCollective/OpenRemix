// Remix asset packages (.pkg): packaged textures load as their loose DDS would,
// GDeflate blobs inflate across RTX IO's 4 MiB stream boundaries, previews read
// only the levels that fit, and lookups follow the folders and package order.
#include "scene/fixtures.h"
#include "scene/images.h"
#include "scene/packages.h"
#include <libdeflate.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

#ifdef small
#undef small // Windows RPC headers
#endif

using namespace remix::scene;
using namespace remix::test;
namespace fs = std::filesystem;

namespace {
  std::mt19937 rng(20261207);
  // Longer than packages.cpp's recheckInterval: a folder is looked at again.
  void waitForRecheck() { std::this_thread::sleep_for(std::chrono::milliseconds(1100)); }
  constexpr size_t tileSize = 64 * 1024, streamBytes = 4u << 20;

  template <class T> void append(std::vector<uint8_t> &out, T value) {
    const auto at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
  }
  // A GDEFLATE_1_0 blob as RTX IO's packager writes it: 64 KiB tiles in streams of
  // at most 4 MiB, each stream at a 4 MiB boundary of the blob.
  std::vector<uint8_t> gdeflate(const std::vector<uint8_t> &data) {
    auto *compressor = libdeflate_alloc_gdeflate_compressor(6);
    require(compressor, "GDeflate compressor");
    std::vector<std::vector<uint8_t>> tiles;
    for (size_t at = 0; at < data.size(); at += tileSize) {
      size_t pages = 0;
      const size_t bytes = std::min(tileSize, data.size() - at);
      std::vector<uint8_t> tile(libdeflate_gdeflate_compress_bound(compressor, bytes, &pages));
      require(pages == 1, "one page per tile");
      libdeflate_gdeflate_out_page page{tile.data(), tile.size()};
      require(libdeflate_gdeflate_compress(compressor, data.data() + at, bytes, &page, 1) != 0, "tile compressed");
      tile.resize(page.nbytes);
      tiles.push_back(std::move(tile));
    }
    libdeflate_free_gdeflate_compressor(compressor);
    std::vector<uint8_t> out;
    for (size_t first = 0; first < tiles.size();) {
      size_t count = 0, bytes = 8;
      while (first + count < tiles.size() && bytes + 4 + tiles[first + count].size() <= streamBytes)
        bytes += 4 + tiles[first + count++].size();
      const bool lastStream = first + count == tiles.size();
      const uint32_t last = lastStream && data.size() % tileSize ? uint32_t(data.size() % tileSize) : 0;
      out.resize((out.size() + streamBytes - 1) / streamBytes * streamBytes);
      append<uint8_t>(out, 4);
      append<uint8_t>(out, 0xfb);
      append<uint16_t>(out, 0);
      append<uint32_t>(out, 6 | uint32_t(count) << 4 | last << 14);
      append<uint32_t>(out, uint32_t(tiles[first + count - 1].size()));
      uint32_t offset = 0;
      for (size_t t = 0; t + 1 < count; ++t)
        append<uint32_t>(out, offset += uint32_t(tiles[first + t].size()));
      for (size_t t = 0; t < count; ++t)
        out.insert(out.end(), tiles[first + t].begin(), tiles[first + t].end());
      first += count;
    }
    return out;
  }

  struct Texture {
    std::string name;
    uint8_t format; // VkFormat
    uint32_t width, height, mips, tailMips;
    bool compress;
    std::vector<std::vector<uint8_t>> levels;
  };
  uint64_t levelSize(uint8_t format, uint32_t width, uint32_t height) {
    const uint32_t block = format == 131 ? 8 : format == 145 ? 16 : 0;
    return block ? uint64_t((width + 3) / 4) * ((height + 3) / 4) * block : uint64_t(width) * height * 4;
  }
  Texture texture(std::string name, uint8_t format, uint32_t width, uint32_t height, uint32_t mips, uint32_t tailMips,
                  bool compress, bool random = true) {
    Texture t{std::move(name), format, width, height, mips, tailMips, compress, {}};
    for (uint32_t level = 0; level < mips; ++level) {
      std::vector<uint8_t> data(levelSize(format, std::max(1u, width >> level), std::max(1u, height >> level)));
      for (size_t i = 0; i < data.size(); ++i)
        data[i] = random ? uint8_t(rng()) : uint8_t(i * 7 + level);
      t.levels.push_back(std::move(data));
    }
    return t;
  }
  void writePackage(const fs::path &file, const std::vector<Texture> &textures) {
    std::vector<uint8_t> out;
    append<uint32_t>(out, 0xbaadd00d);
    append<uint32_t>(out, 1);
    append<uint64_t>(out, 0);
    struct Blob {
      uint64_t offset;
      uint8_t compression;
      uint32_t size, crc;
    };
    std::vector<Blob> blobs;
    std::vector<std::vector<uint8_t>> assets;
    const auto blob = [&](const std::vector<uint8_t> &data, bool compress) {
      const auto bytes = compress ? gdeflate(data) : data;
      blobs.push_back({out.size(), uint8_t(compress), uint32_t(bytes.size()),
                       uint32_t(libdeflate_crc32(0, data.data(), data.size()))});
      out.insert(out.end(), bytes.begin(), bytes.end());
      return uint16_t(blobs.size() - 1);
    };
    for (const auto &t : textures) {
      const uint32_t loose = t.mips - t.tailMips;
      uint16_t base = uint16_t(blobs.size()), tail = 0;
      for (uint32_t level = 0; level < loose; ++level)
        blob(t.levels[level], t.compress);
      if (t.tailMips) {
        std::vector<uint8_t> packed;
        for (uint32_t level = loose; level < t.mips; ++level)
          packed.insert(packed.end(), t.levels[level].begin(), t.levels[level].end());
        tail = blob(packed, t.compress);
      }
      std::vector<uint8_t> asset;
      append<uint16_t>(asset, uint16_t(assets.size()));
      append<uint8_t>(asset, 2); // IMAGE_2D
      append<uint8_t>(asset, t.format);
      append<uint16_t>(asset, uint16_t(t.width));
      append<uint16_t>(asset, uint16_t(t.height));
      append<uint16_t>(asset, 1);
      append<uint16_t>(asset, uint16_t(t.mips));
      append<uint16_t>(asset, uint16_t(t.tailMips));
      append<uint16_t>(asset, 1);
      append<uint16_t>(asset, base);
      append<uint16_t>(asset, tail);
      require(asset.size() == 20, "asset description size");
      assets.push_back(std::move(asset));
    }
    const uint64_t dictionary = out.size();
    std::memcpy(out.data() + 8, &dictionary, 8);
    append<uint16_t>(out, uint16_t(assets.size()));
    append<uint16_t>(out, uint16_t(blobs.size()));
    for (const auto &a : assets)
      out.insert(out.end(), a.begin(), a.end());
    for (const auto &b : blobs) {
      append<uint64_t>(out, b.offset | uint64_t(b.compression) << 40);
      append<uint32_t>(out, b.size);
      append<uint32_t>(out, b.crc);
    }
    for (const auto &t : textures)
      out.insert(out.end(), t.name.c_str(), t.name.c_str() + t.name.size() + 1);
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char *>(out.data()), std::streamsize(out.size()));
  }

  std::vector<uint8_t> concat(const Texture &t, uint32_t first) {
    std::vector<uint8_t> out;
    for (uint32_t level = first; level < t.mips; ++level)
      out.insert(out.end(), t.levels[level].begin(), t.levels[level].end());
    return out;
  }
  void expectBlocks(const Pixels &pixels, const Texture &t, uint32_t first, const char *what) {
    require(pixels.compressed != nullptr, what);
    require(pixels.width == std::max(1u, t.width >> first) && pixels.height == std::max(1u, t.height >> first), what);
    require(pixels.compressed->levels == t.mips - first, what);
    require(pixels.compressed->upload == concat(t, first), what);
  }
} // namespace

int main(int argc, char **argv) {
  const fs::path root = fs::path(argc > 1 ? argv[1] : "packages") / "mods" / "packaged";
  fs::remove_all(root.parent_path());

  // BC7 whose 8 MiB level 0 spans three RTX IO streams (random blocks do not
  // compress), five loose levels and an eight-level tail; a BC1 one that compresses;
  // an RGBA8 one stored uncompressed, all of it in the tail.
  const auto large = texture("assets\\Textures\\Wall.a.rtex.dds", 145, 4096, 2048, 13, 8, true);
  const auto small = texture("assets\\textures\\floor.n.rtex.dds", 131, 260, 130, 9, 4, true, false);
  const auto plain = texture("assets\\textures\\ui.dds", 37, 16, 8, 5, 5, false);
  writePackage(root / "mod_00.pkg", {large, small, plain});

  // A host may serve the bytes directly from an archive. A preview should
  // read only the mip tail. A loose edit and a reset both bypass the host.
  struct Host {
    std::vector<uint8_t> data;
    uint64_t bytes = 0;
    bool shortRead = false;
  } host{readPackaged(root / "assets/textures/wall.a.rtex.dds")};
  const auto hosted = root / "host.dds";
  remixapi_TextureReaderEXT reader{sizeof(reader), 1, &host, nullptr, 123};
  reader.read = [](void *userData, const char *path, uint64_t offset, void *out, uint64_t size) -> uint64_t {
    auto &h = *static_cast<Host *>(userData);
    if (!std::string_view(path).ends_with("/host.dds"))
      return 0;
    if (!out)
      return h.data.size();
    require(offset <= h.data.size() && size <= h.data.size() - offset, "bounded host read");
    std::memcpy(out, h.data.data() + offset, size);
    h.bytes += size;
    return size - h.shortRead;
  };
  require(!setTextureReader(&reader) && textureReaderKey() == 123, "register host");
  expectBlocks(loadTexturePreview(hosted, 256), large, 4, "host preview");
  require(host.bytes == 148 + concat(large, 4).size(), "preview skips large mips");
  expectBlocks(loadTexture(hosted), large, 0, "host full texture");
  host.shortRead = true;
  rejected([&] { loadTexture(hosted); });
  const auto loose = readPackaged(root / "assets/textures/floor.n.rtex.dds");
  std::ofstream(hosted, std::ios::binary).write(reinterpret_cast<const char *>(loose.data()), loose.size());
  expectBlocks(loadTexture(hosted), small, 0, "loose edit wins");
  fs::remove(hosted);
  require(!setTextureReader(nullptr) && !readHostTexture(hosted), "reset host");

  // Lookups: matched without case or separator style, from the nearest folder.
  require(packageOf(root / "assets/textures/wall.a.rtex.dds") == root / "mod_00.pkg", "case-insensitive lookup");
  require(packageOf(root / "assets/textures/missing.dds").empty(), "missing texture found");
  require(packageOf(root.parent_path() / "assets/textures/ui.dds").empty(), "package names are folder-relative");
  require(readPackaged(root / "assets/textures/missing.dds").empty(), "missing texture read");

  const auto start = std::chrono::steady_clock::now();
  expectBlocks(loadTexture(root / "assets/Textures/Wall.a.rtex.dds"), large, 0, "BC7 across streams");
  std::printf("4096x2048 BC7 package load: %.1f ms\n",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  expectBlocks(loadTexture(root / "assets/textures/floor.n.rtex.dds"), small, 0, "BC1 with partial blocks");
  {
    const auto pixels = loadTexture(root / "assets/textures/ui.dds");
    require(!pixels.compressed && pixels.width == 16 && pixels.height == 8 && pixels.mips.size() == 5,
            "RGBA8 texture shape");
    for (uint32_t level = 0; level < 5; ++level)
      require(pixels.mips[level] == plain.levels[level], "RGBA8 levels stored uncompressed");
  }

  // Previews: the largest level that fits, above (level 4) and inside (level 7,
  // the tail's third) the tail, and the whole texture when one already fits.
  expectBlocks(loadTexturePreview(root / "assets/textures/wall.a.rtex.dds", 256), large, 4, "preview from a loose level");
  expectBlocks(loadTexturePreview(root / "assets/textures/wall.a.rtex.dds", 32), large, 7, "preview inside the tail");
  expectBlocks(loadTexturePreview(root / "assets/textures/floor.n.rtex.dds", 4096), small, 0, "preview of a small texture");
  {
    const auto dds = readPackaged(root / "assets/textures/wall.a.rtex.dds", 32);
    require(dds.size() == 148 + concat(large, 7).size(), "preview reads only the levels that fit");
  }

  // A loose file wins over its packaged copy.
  {
    const auto loose = root / "assets/textures/ui.dds";
    fs::create_directories(loose.parent_path());
    const auto dds = readPackaged(loose);
    std::ofstream(loose, std::ios::binary).write(reinterpret_cast<const char *>(dds.data()), std::streamsize(dds.size()));
    require(loadTexture(loose).mips[0] == plain.levels[0], "loose copy loads");
    fs::remove(loose);
  }

  // The alphabetically last package wins, and a rewritten package is read again.
  auto replaced = texture("assets\\textures\\floor.n.rtex.dds", 131, 64, 64, 7, 3, true);
  writePackage(root / "mod_01.pkg", {replaced});
  waitForRecheck();
  require(packageOf(root / "assets/textures/floor.n.rtex.dds") == root / "mod_01.pkg", "later package wins");
  expectBlocks(loadTexture(root / "assets/textures/floor.n.rtex.dds"), replaced, 0, "later package's texture");
  require(packageOf(root / "assets/textures/wall.a.rtex.dds") == root / "mod_00.pkg", "earlier package still read");
  replaced = texture("assets\\textures\\floor.n.rtex.dds", 131, 32, 32, 6, 6, true);
  fs::remove(root / "mod_01.pkg");
  writePackage(root / "mod_01.pkg", {replaced});
  waitForRecheck();
  expectBlocks(loadTexture(root / "assets/textures/floor.n.rtex.dds"), replaced, 0, "rewritten package");

  // A package that does not mount yet (half copied) is tried again once it changes.
  {
    const auto file = root / "mod_03.pkg";
    std::ofstream(file, std::ios::binary).write("\x0d\xd0\xad\xba", 4);
    waitForRecheck();
    require(packageOf(root / "assets/textures/late.dds").empty(), "partial package mounted");
    writePackage(file, {texture("assets\\textures\\late.dds", 131, 8, 8, 1, 1, true)});
    waitForRecheck();
    require(packageOf(root / "assets/textures/late.dds") == file, "completed package not mounted");
  }

  // Damage is rejected, not misread: a tile table pointing past its blob, a tile
  // cut to a few bytes (the decoder reads on past such a tile: into the zero
  // padding, not past the buffer), and a blob whose CRC32 does not match.
  {
    auto broken = texture("assets\\textures\\broken.dds", 145, 256, 256, 3, 1, true);
    writePackage(root / "mod_02.pkg", {broken});
    std::fstream file(root / "mod_02.pkg", std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(16 + 8); // the first stream's last-tile size
    const uint32_t past = 1u << 30;
    file.write(reinterpret_cast<const char *>(&past), sizeof(past));
    file.close();

    auto cut = texture("assets\\textures\\cut.dds", 145, 64, 64, 1, 1, true);
    writePackage(root / "mod_04.pkg", {cut});
    std::fstream c(root / "mod_04.pkg", std::ios::binary | std::ios::in | std::ios::out);
    const uint32_t tiny = 4;
    c.seekp(16 + 8);
    c.write(reinterpret_cast<const char *>(&tiny), sizeof(tiny));
    c.close();

    auto wrong = texture("assets\\textures\\wrong.dds", 37, 4, 4, 1, 1, false);
    writePackage(root / "mod_05.pkg", {wrong});
    std::fstream w(root / "mod_05.pkg", std::ios::binary | std::ios::in | std::ios::out);
    w.seekp(16); // the blob's first texel
    w.put(char(wrong.levels[0][0] ^ 0xff));
    w.close();
    waitForRecheck();
    for (const char *name : {"broken.dds", "cut.dds", "wrong.dds"})
      require(!packageOf(root / "assets/textures" / name).empty(), "damaged package not mounted");
    rejected([&] { loadTexture(root / "assets/textures/broken.dds"); });
    rejected([&] { loadTexture(root / "assets/textures/cut.dds"); });
    rejected([&] { loadTexture(root / "assets/textures/wrong.dds"); });
  }
  std::printf("Remix asset packages: OK\n");
  return 0;
}
