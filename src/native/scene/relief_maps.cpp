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

    // The source's levels with R as the height; level 0 also as depths.
    struct Heights {
      Pixels pixels; // the source's 8-bit and float levels, decoded
      bool hdr = false;
      DepthField field;
    };
    bool readHeights(const Texture &texture, Heights &out) {
      const auto &source = texture.pixels;
      try {
        out.pixels = source.compressed ? decodeCompressed(source) : source;
      } catch (...) {
        return false;
      }
      const auto &p = out.pixels;
      if (!p.width || !p.height || p.mips.empty() || p.mips[0].size() < size_t(p.width) * p.height * 4)
        return false;
      out.hdr = !p.hdrMips.empty();
      out.field.width = p.width;
      out.field.height = p.height;
      out.field.depth.resize(size_t(p.width) * p.height);
      for (size_t i = 0; i < out.field.depth.size(); ++i) {
        const float h = out.hdr ? std::clamp(p.hdrMips[0][4 * i], 0.f, 1.f) : p.mips[0][4 * i] / 255.f;
        out.field.depth[i] = 1 - h;
      }
      return true;
    }
    // The field texture: R the height, G the stored cones at level 0 (empty:
    // zero), B 0, A 1.
    std::shared_ptr<Texture> fieldTexture(const Heights &heights, const std::vector<uint16_t> &cones, uint32_t levels) {
      const auto &p = heights.pixels;
      auto texture = std::make_shared<Texture>();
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
      if (heights.hdr) {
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
      }
      for (size_t i = 0; i < cones.size(); ++i) {
        out.mips[0][4 * i + 1] = uint8_t(heights.hdr ? cones[i] >> 8 : cones[i]);
        if (heights.hdr)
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
    std::filesystem::path cacheDirectory; // empty: not written
    std::atomic<bool> cancelled{false}, done{false};
    std::vector<uint16_t> cones; // stored values, once done (empty when cancelled)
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
      if (!job->cancelled) {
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
          job->cones = stored(ratios, job->key.levels);
          if (!job->cacheDirectory.empty())
            writeCache(job->cacheDirectory, job->key, job->cones);
        }
      }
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
      return s;
    };
    if (fields(previous) == fields(resolved))
      return false;
    cancelAll();
    const bool any = !m_entries.empty() || previous.enabled != resolved.enabled;
    m_entries.clear();
    return any;
  }

  Maps::Entry Maps::make(const std::shared_ptr<Texture> &height) {
    Entry entry;
    entry.source = height;
    entry.field.texture = height;
    const auto &p = height->pixels;
    if (!m_settings.cones || height->dynamic || !p.width || !p.height || p.width > m_settings.maxResolution ||
        p.height > m_settings.maxResolution)
      return entry;
    Heights heights;
    if (!readHeights(*height, heights))
      return entry;
    const auto params = generationParams(p.width, p.height, m_settings.nearRadius, m_settings.raySteps);
    CacheKey key;
    key.source = height->getHash();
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

  Maps::Field Maps::field(const std::shared_ptr<Texture> &height) {
    if (!height || !m_settings.enabled)
      return {};
    auto it = m_entries.find(height.get());
    if (it != m_entries.end() && it->second.source.lock() == height)
      return it->second.field;
    if (it != m_entries.end() && it->second.job)
      it->second.job->cancelled = true;
    return (m_entries[height.get()] = make(height)).field;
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
      if (entry.job && entry.job->done) {
        auto job = std::move(entry.job);
        if (!job->cones.empty()) {
          entry.field.texture = fieldTexture(job->heights, job->cones, job->key.levels);
          entry.full = true;
          changed = true;
        }
      }
      ++it;
    }
    return changed;
  }

  Maps::Progress Maps::progress() const {
    Progress progress;
    for (const auto &[key, entry] : m_entries) {
      if (!entry.field.cones)
        continue;
      ++progress.maps;
      progress.full += entry.full;
      progress.coarse += !entry.full;
      progress.pending += entry.job != nullptr;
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
