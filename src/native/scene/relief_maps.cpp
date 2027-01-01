// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/rtx_render/rtx_fork_pom_cone_map.cpp (MIT; LICENSE-sccr.txt).
#include "scene/relief_maps.h"
#include "platform/utf8_path.h"
#include "platform/workers.h"
#include "scene/images.h"
#include "scene/relief_cones.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>

namespace remix::scene::relief {
  std::filesystem::path defaultCacheDirectory() {
    const char *config = std::getenv("REMIX_CONFIG_DIR");
    return (config && *config ? utf8Path(config) : std::filesystem::current_path() / "openremix") / "cache" /
           "relief_cones";
  }

  void trimCache(const std::filesystem::path &directory, uint64_t maxBytes) {
    struct File {
      std::filesystem::path path;
      std::filesystem::file_time_type time;
      uint64_t size;
    };
    std::vector<File> files;
    uint64_t total = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
      if (it->path().extension() != ".cone" || !it->is_regular_file(error))
        continue;
      File file{it->path(), it->last_write_time(error), it->file_size(error)};
      if (error)
        return;
      total += file.size;
      files.push_back(std::move(file));
    }
    std::sort(files.begin(), files.end(), [](const File &a, const File &b) { return a.time < b.time; });
    for (const auto &file : files) {
      if (total <= maxBytes)
        break;
      if (std::filesystem::remove(file.path, error))
        total -= file.size;
    }
  }

  namespace {
    // What a cache file holds the cones of. Every field counts: a source of
    // the same hash and size generated with other settings is another file.
    struct CacheKey {
      uint64_t source = 0;
      uint32_t width = 0, height = 0, levels = 0, version = Maps::kernelVersion, nearRadius = 0, raySteps = 0;
    };
    struct CacheHeader {
      char magic[4] = {'S', 'C', 'C', 'R'};
      CacheKey key;
    };
    static_assert(sizeof(CacheKey) == 32 && sizeof(CacheHeader) == 40);

    std::filesystem::path cacheFile(const std::filesystem::path &directory, const CacheKey &key) {
      char name[32];
      std::snprintf(name, sizeof(name), "%016llx.cone",
                    static_cast<unsigned long long>(fastHash(&key, sizeof(key), 0x52454c49454full)));
      return directory / name;
    }
    // Stored values (G at mip 0: 8 or 16 bits) or nothing.
    std::vector<uint16_t> readCache(const std::filesystem::path &directory, const CacheKey &key) {
      std::ifstream in(cacheFile(directory, key), std::ios::binary);
      CacheHeader header;
      if (!in || !in.read(reinterpret_cast<char *>(&header), sizeof(header)) || std::memcmp(header.magic, "SCCR", 4) ||
          std::memcmp(&header.key, &key, sizeof(key)))
        return {};
      std::vector<uint16_t> values(size_t(key.width) * key.height);
      if (!in.read(reinterpret_cast<char *>(values.data()), std::streamsize(values.size() * sizeof(uint16_t))))
        return {};
      for (auto v : values)
        if (v > key.levels)
          return {};
      return values;
    }
    void writeCache(const std::filesystem::path &directory, const CacheKey &key, const std::vector<uint16_t> &values) {
      std::error_code error;
      std::filesystem::create_directories(directory, error);
      const auto path = cacheFile(directory, key);
      auto temporary = path;
      temporary += ".tmp";
      {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        CacheHeader header;
        header.key = key;
        out.write(reinterpret_cast<const char *>(&header), sizeof(header));
        out.write(reinterpret_cast<const char *>(values.data()), std::streamsize(values.size() * sizeof(uint16_t)));
        if (!out)
          return void(std::filesystem::remove(temporary, error));
      }
      std::filesystem::rename(temporary, path, error);
      if (error)
        std::filesystem::remove(temporary, error);
    }

    // BC4 (one channel in 4x4 blocks of 8 bytes: two endpoints, then 3 bits a
    // texel): a block's 8 values, as a GPU decodes them (0..255, unrounded).
    void bc4Palette(const uint8_t *block, float palette[8]) {
      const float a = block[0], b = block[1];
      palette[0] = a;
      palette[1] = b;
      if (block[0] > block[1]) {
        for (int i = 1; i < 7; ++i)
          palette[1 + i] = (float(7 - i) * a + float(i) * b) / 7;
      } else {
        for (int i = 1; i < 5; ++i)
          palette[1 + i] = (float(5 - i) * a + float(i) * b) / 5;
        palette[6] = 0;
        palette[7] = 255;
      }
    }
    // A block of 16 values (row-major). Each texel takes the nearest of 8
    // values evenly spaced from the block's least to its greatest; with
    // `down`, the greatest of them that is not above it.
    void bc4Encode(const uint8_t values[16], bool down, uint8_t *block) {
      uint8_t low = 255, high = 0;
      for (int i = 0; i < 16; ++i) {
        low = std::min(low, values[i]);
        high = std::max(high, values[i]);
      }
      block[0] = high;
      block[1] = low;
      uint64_t codes = 0;
      if (high > low) {
        const uint32_t range = uint32_t(high) - low;
        for (int i = 0; i < 16; ++i) {
          // k sevenths of the way from low to high: code 1 is low, 0 is high,
          // 2..7 come down from high.
          const uint32_t above = (uint32_t(values[i]) - low) * 7;
          const uint32_t k = down ? above / range : (above + range / 2) / range;
          codes |= uint64_t(k == 7 ? 0 : k == 0 ? 1 : 8 - k) << (3 * i);
        }
      }
      for (int i = 0; i < 6; ++i)
        block[2 + i] = uint8_t(codes >> (8 * i));
    }
    size_t bc4LevelBytes(uint32_t width, uint32_t height) { return size_t((width + 3) / 4) * ((height + 3) / 4) * 8; }
    // One channel of an RGBA8 level (or a level of single values, stride 1).
    std::vector<uint8_t> bc4Level(const uint8_t *texels, size_t stride, uint32_t width, uint32_t height, bool down) {
      const uint32_t blocksWide = (width + 3) / 4, blocksHigh = (height + 3) / 4;
      std::vector<uint8_t> out(size_t(blocksWide) * blocksHigh * 8);
      for (uint32_t by = 0; by < blocksHigh; ++by)
        for (uint32_t bx = 0; bx < blocksWide; ++bx) {
          uint8_t values[16];
          for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 4; ++x) {
              // Past the edge: the edge's texel, which adds no value to the block.
              const uint32_t sx = std::min(bx * 4 + x, width - 1), sy = std::min(by * 4 + y, height - 1);
              values[y * 4 + x] = texels[(size_t(sy) * width + sx) * stride];
            }
          bc4Encode(values, down, out.data() + (size_t(by) * blocksWide + bx) * 8);
        }
      return out;
    }

    // The source's levels with R as the height; level 0 also as depths.
    struct Heights {
      uint32_t width = 0, height = 0;
      bool hdr = false;
      // A float source: its 8-bit and float levels, decoded (the field is
      // RGBA32F). Any other: every level's heights as BC4 blocks, the blocks of
      // a BC4 or BC5 source as they are (the field is BC5: a 4096x4096 one
      // takes 21 MiB with its levels where RGBA8 took 85).
      Pixels pixels;
      std::vector<std::vector<uint8_t>> blocks;
      // Level 0 as the GPU reads it. Empty in a queued job: depths() makes it.
      DepthField field;
    };
    void depths(Heights &heights) {
      auto &field = heights.field;
      field.width = heights.width;
      field.height = heights.height;
      field.depth.resize(size_t(heights.width) * heights.height);
      if (heights.hdr) {
        for (size_t i = 0; i < field.depth.size(); ++i)
          field.depth[i] = 1 - std::clamp(heights.pixels.hdrMips[0][4 * i], 0.f, 1.f);
        return;
      }
      const uint32_t blocksWide = (heights.width + 3) / 4, blocksHigh = (heights.height + 3) / 4;
      const auto &level = heights.blocks[0];
      for (uint32_t by = 0; by < blocksHigh; ++by)
        for (uint32_t bx = 0; bx < blocksWide; ++bx) {
          const uint8_t *block = level.data() + (size_t(by) * blocksWide + bx) * 8;
          float palette[8];
          bc4Palette(block, palette);
          uint64_t codes = 0;
          for (int i = 0; i < 6; ++i)
            codes |= uint64_t(block[2 + i]) << (8 * i);
          for (uint32_t y = 0; y < 4 && by * 4 + y < heights.height; ++y)
            for (uint32_t x = 0; x < 4 && bx * 4 + x < heights.width; ++x)
              field.depth[size_t(by * 4 + y) * heights.width + bx * 4 + x] =
                  1 - palette[(codes >> (3 * (y * 4 + x))) & 7] / 255.f;
        }
    }
    // The red blocks of a BC4 or BC5 source as they are: no decode, and the
    // same heights. False when its payload is gone (uploaded and released).
    bool readBlocks(const Pixels &source, Heights &out) {
      const auto &compressed = *source.compressed;
      const size_t stride = compressed.block == 4 ? 8 : 16;
      size_t offset = 0;
      for (uint32_t level = 0, w = source.width, h = source.height; level < compressed.levels; ++level) {
        const size_t bytes = bc4LevelBytes(w, h);
        if (offset + bytes / 8 * stride > compressed.upload.size())
          return false;
        auto &blocks = out.blocks.emplace_back(bytes);
        for (size_t block = 0; block < bytes / 8; ++block)
          std::memcpy(blocks.data() + block * 8, compressed.upload.data() + offset + block * stride, 8);
        offset += bytes / 8 * stride;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
      }
      return !out.blocks.empty();
    }
    // Edits the heights of every level (scene/relief_edges.h): level 0 as the
    // field had them, the others as its means.
    void editHeights(Heights &heights, const EdgeParams &params, const Rows &rows) {
      std::vector<float> level(heights.field.depth.size());
      for (size_t i = 0; i < level.size(); ++i)
        level[i] = 1 - heights.field.depth[i];
      editEdges(level, heights.width, heights.height, params, rows);
      const size_t levels = heights.hdr ? heights.pixels.hdrMips.size() : heights.blocks.size();
      std::vector<uint8_t> bytes;
      for (uint32_t i = 0, w = heights.width, h = heights.height; i < levels; ++i) {
        if (i) {
          level = halveHeights(level, w, h);
          w = std::max(1u, w / 2);
          h = std::max(1u, h / 2);
        }
        bytes.resize(level.size());
        for (size_t t = 0; t < level.size(); ++t)
          bytes[t] = uint8_t(std::lround(level[t] * 255));
        if (!heights.hdr) {
          heights.blocks[i] = bc4Level(bytes.data(), 1, w, h, false);
          continue;
        }
        auto &hdr = heights.pixels.hdrMips[i];
        for (size_t t = 0; t < level.size() && 4 * t < hdr.size(); ++t)
          hdr[4 * t] = level[t];
        if (i < heights.pixels.mips.size())
          for (size_t t = 0; t < level.size() && 4 * t < heights.pixels.mips[i].size(); ++t)
            heights.pixels.mips[i][4 * t] = bytes[t];
      }
      depths(heights);
    }
    // The source of a cache key: the map, or the map and its edits.
    uint64_t sourceKey(uint64_t hash, const EdgeParams &params) {
      if (!params.any())
        return hash;
      const float words[] = {params.step,          params.curve, params.minHeight,           params.cut,
                             float(params.radius), params.slope, float(params.smoothRadius), float(Maps::edgesVersion)};
      return fastHash(words, sizeof(words), hash);
    }
    // (With the blocks already read, only the depths are made.)
    bool readHeights(const Pixels &source, Heights &out) {
      if (!out.blocks.empty()) {
        depths(out);
        return true;
      }
      out.width = source.width;
      out.height = source.height;
      if (!out.width || !out.height)
        return false;
      const auto *compressed = source.compressed.get();
      if (compressed && (compressed->block == 4 || compressed->block == 5)) {
        if (!readBlocks(source, out))
          return false;
        depths(out);
        return true;
      }
      Pixels decoded;
      try {
        decoded = compressed ? decodeCompressed(source) : source;
      } catch (...) {
        return false;
      }
      const auto &p = decoded;
      if (p.mips.empty() || p.mips[0].size() < size_t(p.width) * p.height * 4)
        return false;
      out.hdr = !p.hdrMips.empty();
      if (out.hdr) {
        out.pixels = std::move(decoded);
        depths(out);
        return true;
      }
      for (uint32_t level = 0, w = out.width, h = out.height; level < p.mips.size(); ++level) {
        if (p.mips[level].size() < size_t(w) * h * 4)
          break;
        out.blocks.push_back(bc4Level(p.mips[level].data(), 4, w, h, false));
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
      }
      depths(out);
      return true;
    }
    // The field texture: R the height, G the stored cones at level 0 (empty:
    // zero). A float source's is RGBA32F (B 0, A 1); any other's is BC5, its
    // cones the greatest value of their block's eight that is not above them
    // (a cone read back never exceeds the one stored).
    std::shared_ptr<Texture> fieldTexture(const Heights &heights, const std::vector<uint16_t> &cones, uint32_t levels) {
      auto texture = std::make_shared<Texture>();
      if (!heights.hdr) {
        std::vector<uint8_t> coneBlocks;
        if (!cones.empty()) {
          std::vector<uint8_t> values(cones.size());
          for (size_t i = 0; i < cones.size(); ++i)
            values[i] = uint8_t(std::min<uint16_t>(cones[i], 255));
          coneBlocks = bc4Level(values.data(), 1, heights.width, heights.height, true);
        }
        size_t total = 0;
        for (const auto &level : heights.blocks)
          total += level.size() * 2;
        std::vector<uint8_t> upload(total, 0);
        size_t offset = 0;
        for (size_t level = 0; level < heights.blocks.size(); ++level) {
          const auto &red = heights.blocks[level];
          for (size_t block = 0; block < red.size() / 8; ++block, offset += 16) {
            std::memcpy(upload.data() + offset, red.data() + block * 8, 8);
            if (!level && !coneBlocks.empty())
              std::memcpy(upload.data() + offset + 8, coneBlocks.data() + block * 8, 8);
          }
        }
        remixapi_TextureInfo info = {};
        info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
        info.width = heights.width;
        info.height = heights.height;
        info.depth = 1;
        info.mipLevels = uint32_t(heights.blocks.size());
        info.format = REMIXAPI_FORMAT_BC5_UNORM;
        info.data = upload.data();
        info.dataSize = upload.size();
        texture->pixels = compressTexture(info);
        texture->pixels.srgb = false;
        texture->pixels.twoChannel = false; // Height and cone, not a normal's X and Y.
        texture->hash = texture->fingerprint();
        return texture;
      }
      const auto &p = heights.pixels;
      auto &out = texture->pixels;
      out.width = p.width;
      out.height = p.height;
      out.srgb = false;
      out.mips.resize(p.mips.size());
      for (size_t level = 0; level < p.mips.size(); ++level) {
        const auto &in = p.mips[level];
        auto &mip = out.mips[level];
        mip.assign(in.size(), 0);
        for (size_t i = 0; i + 3 < in.size(); i += 4) {
          mip[i] = in[i];
          mip[i + 3] = 255;
        }
      }
      out.hdrMips.resize(p.hdrMips.size());
      for (size_t level = 0; level < p.hdrMips.size(); ++level) {
        const auto &in = p.hdrMips[level];
        auto &mip = out.hdrMips[level];
        mip.assign(in.size(), 0.f);
        for (size_t i = 0; i + 3 < in.size(); i += 4) {
          mip[i] = std::isfinite(in[i]) ? std::clamp(in[i], 0.f, 1.f) : 0.f;
          mip[i + 3] = 1;
        }
      }
      for (size_t i = 0; i < cones.size(); ++i) {
        out.mips[0][4 * i + 1] = uint8_t(cones[i] >> 8);
        out.hdrMips[0][4 * i + 1] = float(cones[i]) / float(levels);
      }
      texture->hash = texture->fingerprint();
      return texture;
    }
    std::vector<uint16_t> stored(const std::vector<float> &ratios, uint32_t levels) {
      std::vector<uint16_t> values(ratios.size());
      for (size_t i = 0; i < ratios.size(); ++i)
        values[i] = uint16_t(std::lround(storedCone(ratios[i], float(levels)) * float(levels)));
      return values;
    }
  } // namespace

  // Full generation of one map on the background thread.
  struct Maps::Job {
    Heights heights;
    CacheKey key;
    GenerationParams params;
    EdgeParams edges;
    std::filesystem::path cacheDirectory; // empty: not written
    std::atomic<bool> cancelled{false}, done{false};
    // A map over immediateTexels: its heights, its cached or coarse cones and
    // its first field are the thread's too, from one of these. The frame that
    // creates the material of a 4096x4096 map took a third of a second for
    // them, and a level with a hundred such maps a minute.
    bool prepare = false, readCones = false, coarseOnly = false;
    std::shared_ptr<const Texture> texture; // an uncompressed source (its levels are never released)
    Pixels payload;                         // any other's blocks, copied: the renderer releases the texture's own
    // What the thread made, for collect(): a field, and whether its cones are the full ones.
    std::mutex lock;
    std::shared_ptr<Texture> field;
    bool full = false;
    void publish(std::shared_ptr<Texture> texture, bool fullCones) {
      std::lock_guard guard(lock);
      field = std::move(texture);
      full = fullCones;
    }
  };

  Maps::Maps() : m_thread([this] { work(); }) {}

  Maps::~Maps() {
    cancelAll();
    {
      std::lock_guard lock(m_mutex);
      m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
  }

  void Maps::work() {
    std::unique_ptr<WorkerPool> pool;
    std::unique_lock lock(m_mutex);
    for (;;) {
      m_wake.wait(lock, [&] { return m_stop || !m_queue.empty(); });
      if (m_stop)
        return;
      auto job = std::move(m_queue.front());
      m_queue.pop_front();
      m_running = true;
      lock.unlock();
      if (!pool)
        pool = std::make_unique<WorkerPool>();
      bool generate = !job->cancelled;
      if (generate && job->prepare) {
        generate = readHeights(job->texture ? job->texture->pixels : job->payload, job->heights);
        job->texture.reset();
        job->payload = {};
        if (generate && job->edges.any())
          editHeights(job->heights, job->edges, [&](size_t count, const std::function<void(size_t)> &body) {
            pool->run(count, [&](size_t i) {
              if (!job->cancelled.load(std::memory_order_relaxed))
                body(i);
            });
          });
        generate = generate && !job->cancelled;
        if (generate) {
          job->key.levels = job->heights.hdr ? 65535 : 255;
          if (job->readCones)
            if (auto cones = readCache(job->cacheDirectory, job->key); !cones.empty()) {
              job->publish(fieldTexture(job->heights, cones, job->key.levels), true);
              generate = false;
            }
        }
        if (generate) {
          job->publish(
              fieldTexture(job->heights, stored(coarseRatios(job->heights.field), job->key.levels), job->key.levels),
              false);
          generate = !job->coarseOnly;
        }
      }
      if (generate && !job->cancelled) {
        if (job->heights.field.depth.empty())
          depths(job->heights);
        const auto &field = job->heights.field;
        const auto pyramid = maxPyramid(field, job->params.farLevels);
        std::vector<float> ratios(field.depth.size());
        pool->run(field.height, [&](size_t y) {
          if (job->cancelled.load(std::memory_order_relaxed))
            return;
          for (uint32_t x = 0; x < field.width; ++x)
            ratios[y * field.width + x] = coneRatio(pyramid, job->params, int(x), int(y));
        });
        if (!job->cancelled) {
          const auto cones = stored(ratios, job->key.levels);
          if (!job->cacheDirectory.empty())
            writeCache(job->cacheDirectory, job->key, cones);
          job->publish(fieldTexture(job->heights, cones, job->key.levels), true);
        }
      }
      job->heights = {};
      job->done = true;
      lock.lock();
      m_running = false;
      if (m_queue.empty())
        m_idle.notify_all();
    }
  }

  void Maps::queue(const std::shared_ptr<Job> &job) {
    {
      std::lock_guard lock(m_mutex);
      m_queue.push_back(job);
    }
    m_wake.notify_one();
  }

  void Maps::cancelAll() {
    for (auto &[key, entry] : m_entries)
      if (entry.job)
        entry.job->cancelled = true;
    std::lock_guard lock(m_mutex);
    m_queue.clear();
  }

  void Maps::wait() {
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [&] { return m_queue.empty() && !m_running; });
  }

  bool Maps::configure(const Settings &settings) {
    auto resolved = settings;
    if (resolved.cacheDirectory.empty())
      resolved.cacheDirectory = defaultCacheDirectory();
    if (resolved == m_settings)
      return false;
    const auto previous = m_settings;
    m_settings = resolved;
    if (resolved.diskCache && resolved.enabled && resolved.cones &&
        (!previous.diskCache || !previous.enabled || previous.cacheDirectory != resolved.cacheDirectory ||
         previous.cacheMaxBytes != resolved.cacheMaxBytes))
      trimCache(resolved.cacheDirectory, resolved.cacheMaxBytes);
    auto fields = [](Settings s) {
      s.diskCache = false;
      s.cacheDirectory.clear();
      s.cacheMaxBytes = 0;
      // Settings of an edit that is off, and depths without one, change nothing.
      if (!s.enabled || !s.cones)
        s.edges = {};
      Edges used;
      if (s.edges.any()) {
        used.inScale = s.edges.inScale;
        used.outScale = s.edges.outScale;
      }
      if (s.edges.soften) {
        used.soften = true;
        used.maxAngle = s.edges.maxAngle;
        used.minHeight = s.edges.minHeight;
        used.curve = s.edges.curve;
        used.cut = s.edges.cut;
      }
      if (s.edges.smooth) {
        used.smooth = true;
        used.smoothAngle = s.edges.smoothAngle;
        used.smoothRadius = s.edges.smoothRadius;
      }
      s.edges = used;
      return s;
    };
    if (fields(previous) == fields(resolved))
      return false;
    cancelAll();
    const bool any = !m_entries.empty() || previous.enabled != resolved.enabled;
    m_entries.clear();
    return any;
  }

  Maps::Entry Maps::make(const std::shared_ptr<Texture> &height, float depth) {
    Entry entry;
    entry.source = height;
    entry.field.texture = height;
    const auto &srcHeight =
        (height->encodedSource && !height->pixels.compressed && height->pixels.mips.empty()) ? height->encodedSource : height;
    const auto &p = srcHeight->pixels;
    if (!m_settings.cones || srcHeight->dynamic || !p.width || !p.height || p.width > m_settings.maxResolution ||
        p.height > m_settings.maxResolution)
      return entry;
    const auto params = generationParams(p.width, p.height, m_settings.nearRadius, m_settings.raySteps);
    const auto edges = edgeParams(m_settings.edges, depth, p.width, p.height);
    if (size_t(p.width) * p.height > (edges.any() ? size_t(64) * 64 : immediateTexels)) {
      // Sampled as it is, without cones, until the thread has a field.
      auto job = std::make_shared<Job>();
      if (p.compressed && (p.compressed->block == 4 || p.compressed->block == 5)) {
        job->heights.width = p.width;
        job->heights.height = p.height;
        if (!readBlocks(p, job->heights))
          return entry;
      } else if (p.compressed) {
        if (p.compressed->upload.empty())
          return entry;
        job->payload = p;
        job->payload.compressed = std::make_shared<CompressedPixels>(*p.compressed);
      } else {
        job->texture = srcHeight;
      }
      job->prepare = true;
      job->coarseOnly = m_settings.coarseOnly;
      job->readCones = m_settings.diskCache && !m_settings.coarseOnly;
      job->edges = edges;
      job->key.source = sourceKey(height->getHash(), edges);
      job->key.width = p.width;
      job->key.height = p.height;
      job->key.nearRadius = params.nearRadius;
      job->key.raySteps = params.raySteps;
      job->params = params;
      if (m_settings.diskCache)
        job->cacheDirectory = m_settings.cacheDirectory;
      entry.job = job;
      queue(job);
      return entry;
    }
    Heights heights;
    if (!readHeights(p, heights))
      return entry;
    if (edges.any())
      editHeights(heights, edges, [](size_t count, const std::function<void(size_t)> &body) {
        for (size_t i = 0; i < count; ++i)
          body(i);
      });
    CacheKey key;
    key.source = sourceKey(height->getHash(), edges);
    key.width = p.width;
    key.height = p.height;
    key.levels = heights.hdr ? 65535 : 255;
    key.nearRadius = params.nearRadius;
    key.raySteps = params.raySteps;
    entry.field.cones = true;
    if (m_settings.coarseOnly) {
      entry.field.texture = fieldTexture(heights, stored(coarseRatios(heights.field), key.levels), key.levels);
      return entry;
    }
    if (m_settings.diskCache) {
      if (auto cones = readCache(m_settings.cacheDirectory, key); !cones.empty()) {
        entry.field.texture = fieldTexture(heights, cones, key.levels);
        entry.full = true;
        return entry;
      }
    }
    // One tile or less: generated now (Remix Plus does it within a frame).
    if (size_t(p.width) * p.height <= 64 * 64) {
      const auto pyramid = maxPyramid(heights.field, params.farLevels);
      std::vector<float> ratios(heights.field.depth.size());
      for (uint32_t y = 0; y < p.height; ++y)
        for (uint32_t x = 0; x < p.width; ++x)
          ratios[size_t(y) * p.width + x] = coneRatio(pyramid, params, int(x), int(y));
      const auto cones = stored(ratios, key.levels);
      if (m_settings.diskCache)
        writeCache(m_settings.cacheDirectory, key, cones);
      entry.field.texture = fieldTexture(heights, cones, key.levels);
      entry.full = true;
      return entry;
    }
    entry.field.texture = fieldTexture(heights, stored(coarseRatios(heights.field), key.levels), key.levels);
    auto job = std::make_shared<Job>();
    job->heights = std::move(heights);
    job->key = key;
    job->params = params;
    if (m_settings.diskCache)
      job->cacheDirectory = m_settings.cacheDirectory;
    entry.job = job;
    queue(job);
    return entry;
  }

  Maps::Field Maps::field(const std::shared_ptr<Texture> &height, float displaceIn, float displaceOut) {
    if (!height || !m_settings.enabled)
      return {};
    float depth = 0;
    if (const auto &e = m_settings.edges; m_settings.cones && e.any()) {
      depth = displaceIn * e.inScale + displaceOut * e.outScale;
      if (!(depth > 0) || !std::isfinite(depth))
        depth = 0;
    }
    const Key key{height.get(), depth};
    auto it = m_entries.find(key);
    if (it != m_entries.end() && it->second.source.lock() == height)
      return it->second.field;
    if (it != m_entries.end() && it->second.job)
      it->second.job->cancelled = true;
    return (m_entries[key] = make(height, depth)).field;
  }

  bool Maps::collect() {
    bool changed = false;
    for (auto it = m_entries.begin(); it != m_entries.end();) {
      auto &entry = it->second;
      if (entry.source.expired()) {
        if (entry.job)
          entry.job->cancelled = true;
        it = m_entries.erase(it);
        continue;
      }
      if (entry.job) {
        // (Done is read first: a field published after this look is taken by the next.)
        const bool done = entry.job->done;
        {
          std::lock_guard guard(entry.job->lock);
          if (entry.job->field) {
            entry.field = {std::move(entry.job->field), true};
            entry.job->field = nullptr;
            entry.full = entry.job->full;
            changed = true;
          }
        }
        if (done)
          entry.job = nullptr;
      }
      const bool unused = it->first.second > 0 && !entry.job && entry.field.texture.use_count() == 1;
      entry.unused = unused ? entry.unused + 1 : 0;
      if (entry.unused > unusedCollects) {
        it = m_entries.erase(it);
        continue;
      }
      ++it;
    }
    return changed;
  }

  Maps::Progress Maps::progress() const {
    Progress progress;
    for (const auto &[key, entry] : m_entries) {
      if (!entry.field.cones) {
        // A large map whose first field is still being made.
        if (entry.job) {
          ++progress.maps;
          ++progress.pending;
        }
        continue;
      }
      ++progress.maps;
      progress.full += entry.full;
      progress.coarse += !entry.full;
      progress.pending += entry.job != nullptr;
      if (const auto &pixels = entry.field.texture->pixels; pixels.compressed)
        for (uint32_t level = 0, w = pixels.width, h = pixels.height; level < pixels.compressed->levels; ++level) {
          progress.bytes += bc4LevelBytes(w, h) * 2;
          w = std::max(1u, w / 2);
          h = std::max(1u, h / 2);
        }
      for (const auto &mip : entry.field.texture->pixels.mips)
        progress.bytes += mip.size();
      for (const auto &mip : entry.field.texture->pixels.hdrMips)
        progress.bytes += mip.size() * sizeof(float);
    }
    return progress;
  }

  bool Maps::conservative() const {
    if (m_settings.coarseOnly)
      return true;
    for (const auto &[key, entry] : m_entries)
      if (entry.full && m_settings.raySteps)
        return false;
    return true;
  }
} // namespace remix::scene::relief
