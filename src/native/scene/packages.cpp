#include "scene/packages.h"
#include <remix/remix_native_ext.h>

#include <libdeflate.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <system_error>
#include <unordered_map>

// The container is dxvk-remix's AssetPackage (rtx_asset_package.h): a 16-byte
// header {magic 0xbaadd00d, version 1, u64 dictionary offset}; at that offset u16
// asset and blob counts, the 20-byte asset descriptions, the 16-byte blob
// descriptions, then one NUL-terminated name per asset to the end of the file.
// A texture has one blob per level above its mip tail and one blob for the tail
// (its last numTailMips levels, packed as in a DDS file).
//
// A blob compressed with RTX IO's GDEFLATE_1_0 is a run of GDeflate tile streams
// (the layout of DirectStorage's GDeflate TileStream), each tile 64 KiB of output.
// RTX IO's stream header differs from DirectStorage's: bytes 0-1 are the codec id
// 4 and its complement 0xfb, 2-3 are zero, and the next 32-bit word holds the tile
// count in bits 4-13 and the size of the last tile (0: a full tile) in bits 14-31.
// Then come the tile offsets: entry 0 is the last tile's compressed size, entry i
// tile i's offset from the end of the table. A stream holds at most about 4 MiB
// of compressed tiles; the next one starts at the following 4 MiB boundary of the
// blob, the gap zero-filled. The data blob CRC32 covers the inflated bytes.

namespace remix::scene {
  namespace {
    constexpr auto invalid = REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    constexpr auto unavailable = REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    constexpr uint32_t packageMagic = 0xbaadd00d;
    constexpr uint32_t packageVersion = 1;
    constexpr size_t tileSize = 64 * 1024;
    // loadTexture's limit on a texture file.
    constexpr uint64_t maxTextureBytes = 512ull * 1024 * 1024;
    // A package's tables (36 bytes and a name per texture): far above any real mod's.
    constexpr uint64_t maxTableBytes = 64ull * 1024 * 1024;
    // The vendored GDeflate decoder refills its bit buffers without checking the
    // end of its input: a damaged tile reads on past it, by at most about an eighth
    // of a tile and a block header before it fails. Blobs are read into a buffer
    // this much longer, zero-filled (zeros fail the decoder's own checks quickly).
    constexpr size_t inflateSlack = tileSize;
    // How long a scanned folder is trusted before its packages are stat'ed again.
    constexpr auto recheckInterval = std::chrono::seconds(1);

    enum class AssetType : uint8_t { unknown, image1d, image2d, image3d, imageCube, buffer };
    struct Asset {
      AssetType type = AssetType::unknown;
      uint8_t format = 0; // VkFormat
      uint16_t width = 0, height = 0, depth = 0;
      uint16_t mips = 0, tailMips = 0, layers = 0;
      uint16_t baseBlob = 0, tailBlob = 0;
    };
    struct Blob {
      uint64_t offset = 0;
      uint8_t compression = 0, flags = 0;
      uint32_t size = 0;
      uint32_t crc = 0; // CRC32 of the inflated bytes; 0: not given
    };
    struct Stamp {
      std::filesystem::file_time_type time{};
      uintmax_t size = 0;
      bool operator==(const Stamp &) const = default;
    };
    struct Package {
      std::filesystem::path file;
      Stamp stamp;
      std::vector<Asset> assets;
      std::vector<Blob> blobs;
      std::unordered_map<std::string, uint32_t> names; // lowercase, '\' separated
    };
    struct Folder {
      std::filesystem::file_time_type time{};
      std::chrono::steady_clock::time_point checked{};
      // Every package file seen, mounted or not: one that failed (say, half
      // copied) is tried again once it changes.
      std::map<std::filesystem::path, Stamp> files;
      std::vector<std::shared_ptr<const Package>> packages; // alphabetically last first
    };

    template <class T> T read(const uint8_t *data) {
      T value;
      std::memcpy(&value, data, sizeof(T));
      return value;
    }
    // A path as UTF-8 text: path::string() throws on Windows for names outside
    // the ANSI code page. (Before C++20, and in GCC 8's library, u8string is std::string.)
    std::string utf8(const std::filesystem::path &path) {
      const auto text = path.generic_u8string();
      return std::string(text.begin(), text.end());
    }
    std::string key(std::string name) {
      for (auto &c : name)
        c = c == '/' ? '\\' : char(std::tolower(static_cast<unsigned char>(c)));
      return name;
    }
    bool stamp(const std::filesystem::path &file, Stamp &out) {
      std::error_code timeError, sizeError;
      out.time = std::filesystem::last_write_time(file, timeError);
      out.size = std::filesystem::file_size(file, sizeError);
      return !timeError && !sizeError;
    }

    // The package's tables, or null when the file is not a package it can read.
    std::shared_ptr<const Package> mount(const std::filesystem::path &file, const Stamp &stamp) {
      std::ifstream in(file, std::ios::binary);
      uint8_t header[16];
      if (!in || !in.read(reinterpret_cast<char *>(header), sizeof(header)))
        return {};
      const uint64_t dictionary = read<uint64_t>(header + 8);
      if (read<uint32_t>(header) != packageMagic || read<uint32_t>(header + 4) != packageVersion ||
          dictionary < sizeof(header) || dictionary + 4 > stamp.size || stamp.size - dictionary > maxTableBytes)
        return {};
      // The tables are small (20 + 16 bytes an entry, a name each): read them whole.
      std::vector<uint8_t> tables(size_t(stamp.size - dictionary));
      in.seekg(std::streamoff(dictionary));
      if (!in.read(reinterpret_cast<char *>(tables.data()), std::streamsize(tables.size())))
        return {};
      const uint16_t assetCount = read<uint16_t>(tables.data()), blobCount = read<uint16_t>(tables.data() + 2);
      const size_t namesAt = 4 + size_t(assetCount) * 20 + size_t(blobCount) * 16;
      if (namesAt > tables.size())
        return {};
      auto package = std::make_shared<Package>();
      package->file = file;
      package->stamp = stamp;
      package->assets.resize(assetCount);
      package->blobs.resize(blobCount);
      for (size_t i = 0; i < assetCount; ++i) {
        const uint8_t *d = tables.data() + 4 + i * 20;
        auto &a = package->assets[i];
        // d[0..1]: name index; dxvk-remix names assets in table order instead.
        a.type = AssetType(d[2]);
        a.format = d[3];
        a.width = read<uint16_t>(d + 4);
        a.height = read<uint16_t>(d + 6);
        a.depth = read<uint16_t>(d + 8);
        a.mips = read<uint16_t>(d + 10);
        a.tailMips = read<uint16_t>(d + 12);
        a.layers = read<uint16_t>(d + 14);
        a.baseBlob = read<uint16_t>(d + 16);
        a.tailBlob = read<uint16_t>(d + 18);
      }
      for (size_t i = 0; i < blobCount; ++i) {
        const uint8_t *d = tables.data() + 4 + size_t(assetCount) * 20 + i * 16;
        const uint64_t bits = read<uint64_t>(d);
        auto &b = package->blobs[i];
        b.offset = bits & ((1ull << 40) - 1);
        b.compression = uint8_t(bits >> 40);
        b.flags = uint8_t(bits >> 48);
        b.size = read<uint32_t>(d + 8);
        b.crc = read<uint32_t>(d + 12);
      }
      const char *name = reinterpret_cast<const char *>(tables.data() + namesAt);
      const char *end = reinterpret_cast<const char *>(tables.data() + tables.size());
      for (uint32_t i = 0; i < assetCount; ++i) {
        const char *stop = static_cast<const char *>(std::memchr(name, 0, size_t(end - name)));
        if (!stop)
          return {};
        package->names.emplace(key(std::string(name, stop)), i);
        name = stop + 1;
      }
      return package;
    }

    std::mutex foldersLock;
    std::map<std::filesystem::path, Folder> folders;

    // The folder's packages, rescanned when the folder or one of its package
    // files changed (checked at most every recheckInterval).
    std::vector<std::shared_ptr<const Package>> packagesIn(const std::filesystem::path &directory) {
      const auto now = std::chrono::steady_clock::now();
      std::lock_guard lock(foldersLock);
      auto &folder = folders[directory];
      if (folder.checked != std::chrono::steady_clock::time_point{} && now - folder.checked < recheckInterval)
        return folder.packages;
      folder.checked = now;
      std::error_code error;
      const auto time = std::filesystem::last_write_time(directory, error);
      if (error) {
        folder = Folder{{}, now, {}, {}};
        return {};
      }
      bool current = folder.time == time;
      for (auto it = folder.files.begin(); current && it != folder.files.end(); ++it) {
        Stamp stamped;
        current = stamp(it->first, stamped) && stamped == it->second;
      }
      if (current)
        return folder.packages;
      std::map<std::string, std::shared_ptr<const Package>, std::greater<>> found;
      std::map<std::filesystem::path, Stamp> files;
      for (auto it = std::filesystem::directory_iterator(directory, error);
           !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
        const auto extension = key(utf8(it->path().extension()));
        std::error_code regular;
        if ((extension != ".pkg" && extension != ".rtxio") || !it->is_regular_file(regular))
          continue;
        Stamp stamped;
        if (!stamp(it->path(), stamped))
          continue;
        files.emplace(it->path(), stamped);
        std::shared_ptr<const Package> package;
        for (const auto &old : folder.packages)
          if (old->file == it->path() && old->stamp == stamped)
            package = old;
        if (!package)
          package = mount(it->path(), stamped);
        if (package)
          found.emplace(utf8(it->path().filename()), std::move(package));
      }
      folder.time = time;
      folder.files = std::move(files);
      folder.packages.clear();
      for (auto &[name, package] : found)
        folder.packages.push_back(std::move(package));
      return folder.packages;
    }

    struct Found {
      std::shared_ptr<const Package> package;
      uint32_t asset = 0;
    };
    // Not found as well for a path the filesystem library rejects.
    Found find(const std::filesystem::path &path) {
      try {
        std::error_code error;
        const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
        if (error || absolute.empty())
          return {};
        for (auto directory = absolute.parent_path();; directory = directory.parent_path()) {
          const auto name = key(utf8(absolute.lexically_relative(directory)));
          for (const auto &package : packagesIn(directory))
            if (auto it = package->names.find(name); it != package->names.end())
              return {package, it->second};
          if (directory == directory.parent_path() || directory.empty())
            return {};
        }
      } catch (const std::system_error &) { // filesystem_error included
        return {};
      }
    }

    struct Format {
      uint32_t dxgi = 0;
      uint32_t blockBytes = 0; // a 4x4 block's, or 0
      uint32_t texelBytes = 0; // an uncompressed texel's
    };
    // The VkFormats loadTexture reads from DDS files, by their DXGI equivalent.
    Format format(uint8_t vk) {
      switch (vk) {
      case 37: return {28, 0, 4};   // R8G8B8A8_UNORM
      case 43: return {29, 0, 4};   // R8G8B8A8_SRGB
      case 44: return {87, 0, 4};   // B8G8R8A8_UNORM
      case 50: return {91, 0, 4};   // B8G8R8A8_SRGB
      case 97: return {10, 0, 8};   // R16G16B16A16_SFLOAT
      case 109: return {2, 0, 16};  // R32G32B32A32_SFLOAT
      case 131:                     // BC1_RGB_UNORM
      case 133: return {71, 8, 0};  // BC1_RGBA_UNORM
      case 132:                     // BC1_RGB_SRGB
      case 134: return {72, 8, 0};  // BC1_RGBA_SRGB
      case 135: return {74, 16, 0}; // BC2_UNORM
      case 136: return {75, 16, 0}; // BC2_SRGB
      case 137: return {77, 16, 0}; // BC3_UNORM
      case 138: return {78, 16, 0}; // BC3_SRGB
      case 139: return {80, 8, 0};  // BC4_UNORM
      case 141: return {83, 16, 0}; // BC5_UNORM
      case 143: return {95, 16, 0}; // BC6H_UFLOAT
      case 144: return {96, 16, 0}; // BC6H_SFLOAT
      case 145: return {98, 16, 0}; // BC7_UNORM
      case 146: return {99, 16, 0}; // BC7_SRGB
      default: throw unavailable;
      }
    }
    uint64_t levelBytes(const Format &f, uint32_t width, uint32_t height) {
      return f.blockBytes ? uint64_t((width + 3) / 4) * ((height + 3) / 4) * f.blockBytes
                          : uint64_t(width) * height * f.texelBytes;
    }

    struct Decompressor {
      libdeflate_gdeflate_decompressor *d = libdeflate_alloc_gdeflate_decompressor();
      ~Decompressor() { libdeflate_free_gdeflate_decompressor(d); }
    };
    // Inflates a GDEFLATE_1_0 blob into exactly out.size() bytes. `in` must be
    // followed by inflateSlack readable bytes.
    void inflate(std::span<const uint8_t> in, std::span<uint8_t> out) {
      thread_local Decompressor decompressor;
      if (!decompressor.d)
        throw std::bad_alloc();
      size_t at = 0, written = 0;
      while (at < in.size()) {
        if (in[at] == 0) { // The zero fill before the next stream.
          ++at;
          continue;
        }
        if (in.size() - at < 8 || in[at] != 4 || in[at + 1] != 0xfb)
          throw invalid;
        const uint32_t word = read<uint32_t>(in.data() + at + 4);
        const uint32_t tiles = word >> 4 & 0x3ff, last = word >> 14;
        if (!tiles || last > tileSize || in.size() - at - 8 < size_t(tiles) * 4)
          throw invalid;
        const uint8_t *table = in.data() + at + 8;
        const size_t data = at + 8 + size_t(tiles) * 4;
        size_t end = data;
        for (uint32_t t = 0; t < tiles; ++t) {
          const size_t begin = t ? read<uint32_t>(table + 4 * t) : 0;
          const size_t next = t + 1 < tiles ? read<uint32_t>(table + 4 * (t + 1)) : begin + read<uint32_t>(table);
          const size_t bytes = t + 1 == tiles && last ? last : tileSize;
          if (next < begin || next > in.size() - data || bytes > out.size() - written)
            throw invalid;
          libdeflate_gdeflate_in_page page{in.data() + data + begin, next - begin};
          size_t produced = 0;
          if (libdeflate_gdeflate_decompress(decompressor.d, &page, 1, out.data() + written, bytes, &produced) !=
                  LIBDEFLATE_SUCCESS ||
              produced != bytes)
            throw invalid;
          written += bytes;
          end = data + next;
        }
        at = end;
      }
      if (written != out.size())
        throw invalid;
    }
    // Appends the blob's bytes (bytes of them once inflated) to out.
    void readBlob(std::ifstream &file, const Package &package, uint32_t index, uint64_t bytes,
                  std::vector<uint8_t> &out) {
      if (index >= package.blobs.size())
        throw invalid;
      const auto &blob = package.blobs[index];
      if (blob.flags) // Scrambled with a key RTX IO is given; never in published mods.
        throw unavailable;
      if (blob.compression > 1)
        throw unavailable;
      if (blob.offset + blob.size > package.stamp.size || (!blob.compression && blob.size != bytes) ||
          bytes > maxTextureBytes)
        throw invalid;
      const size_t at = out.size();
      file.seekg(std::streamoff(blob.offset));
      if (!blob.compression) {
        out.resize(at + blob.size);
        if (!file.read(reinterpret_cast<char *>(out.data() + at), std::streamsize(blob.size)))
          throw invalid;
      } else {
        std::vector<uint8_t> raw(size_t(blob.size) + inflateSlack);
        if (!file.read(reinterpret_cast<char *>(raw.data()), std::streamsize(blob.size)))
          throw invalid;
        out.resize(at + size_t(bytes));
        inflate(std::span<const uint8_t>(raw.data(), blob.size), std::span(out).subspan(at));
      }
      // A package rewritten since it was mounted, or damaged, is not misread.
      if (blob.crc && libdeflate_crc32(0, out.data() + at, out.size() - at) != blob.crc)
        throw invalid;
    }
    void put(std::vector<uint8_t> &data, size_t at, uint32_t value) { std::memcpy(data.data() + at, &value, 4); }
  } // namespace

  namespace {
    // No API mutex on loader threads. Reset waits for outstanding reads before
    // the application is allowed to release its archives.
    std::shared_mutex readerLock;
    remixapi_TextureReaderEXT host{};
  } // namespace

  remixapi_ErrorCode setTextureReader(const remixapi_TextureReaderEXT *reader) {
    if (reader && (reader->structSize != sizeof(*reader) || reader->version != 1 || !reader->read || !reader->cacheKey))
      return invalid;
    std::unique_lock lock(readerLock);
    if (reader && host.read)
      return REMIXAPI_ERROR_CODE_ALREADY_EXISTS;
    host = reader ? *reader : remixapi_TextureReaderEXT{};
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  uint64_t textureReaderKey() {
    std::shared_lock lock(readerLock);
    return host.cacheKey;
  }

  uint64_t readHostTexture(const std::filesystem::path &path, uint64_t offset, void *data, uint64_t bytes) {
    std::shared_lock lock(readerLock);
    if (!host.read || path.empty())
      return 0;
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    if (error)
      return 0;
    const uint64_t n = host.read(host.userData, utf8(absolute.lexically_normal()).c_str(), offset, data, bytes);
    return data ? (n == bytes ? n : 0) : (n <= maxTextureBytes ? n : 0);
  }

  std::filesystem::path packageOf(const std::filesystem::path &path) {
    const auto found = find(path);
    return found.package ? found.package->file : std::filesystem::path();
  }

  std::vector<uint8_t> readPackaged(const std::filesystem::path &path, uint32_t maxEdge) {
    const auto found = find(path);
    if (!found.package)
      return {};
    const auto &package = *found.package;
    const auto &asset = package.assets[found.asset];
    if (asset.type != AssetType::image2d || asset.layers > 1 || asset.depth > 1)
      throw unavailable;
    const auto f = format(asset.format);
    if (!asset.width || !asset.height || !asset.mips || asset.tailMips > asset.mips || asset.mips > 16)
      throw invalid;
    // As loadTexturePreview picks a loose file's level.
    uint32_t first = 0;
    while (maxEdge && uint32_t(std::max(asset.width >> first, asset.height >> first)) > maxEdge && first + 1u < asset.mips)
      ++first;
    const uint32_t loose = asset.mips - asset.tailMips;
    uint64_t total = 0, skipped = 0; // skipped: the tail's levels above `first`
    std::vector<uint64_t> sizes(asset.mips);
    for (uint32_t level = 0; level < asset.mips; ++level) {
      sizes[level] = levelBytes(f, std::max(1, asset.width >> level), std::max(1, asset.height >> level));
      if (level >= first)
        total += sizes[level];
      else if (level >= loose)
        skipped += sizes[level];
    }
    // `skipped` too: the whole tail is read before its upper levels are dropped.
    if (total + skipped > maxTextureBytes)
      throw invalid;

    std::vector<uint8_t> dds(148);
    dds.reserve(148 + size_t(total + skipped));
    std::ifstream file(package.file, std::ios::binary);
    if (!file)
      throw REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    for (uint32_t level = first; level < loose; ++level)
      readBlob(file, package, asset.baseBlob + level, sizes[level], dds);
    if (asset.tailMips) {
      uint64_t tail = 0;
      for (uint32_t level = loose; level < asset.mips; ++level)
        tail += sizes[level];
      readBlob(file, package, asset.tailBlob, tail, dds);
      // The tail's levels above `first` (then the file's only data) are left out.
      dds.erase(dds.begin() + 148, dds.begin() + 148 + ptrdiff_t(skipped));
    }

    const uint32_t width = std::max(1, asset.width >> first), height = std::max(1, asset.height >> first);
    put(dds, 0, 0x20534444); // "DDS "
    put(dds, 4, 124);
    put(dds, 8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000); // caps, size, pixel format, mips, linear size
    put(dds, 12, height);
    put(dds, 16, width);
    put(dds, 20, uint32_t(sizes[first]));
    put(dds, 28, asset.mips - first);
    put(dds, 76, 32);
    put(dds, 80, 0x4);        // DDPF_FOURCC
    put(dds, 84, 0x30315844); // "DX10"
    put(dds, 108, 0x1000 | 0x400000 | 0x8);
    put(dds, 128, f.dxgi);
    put(dds, 132, 3); // 2D
    put(dds, 140, 1); // one array layer
    return dds;
  }
} // namespace remix::scene
