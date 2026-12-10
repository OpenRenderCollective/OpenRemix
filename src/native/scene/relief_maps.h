// Derived height + cone textures of SCCR displacement
// (docs/features/sccr-displacement.md).
// Adapted from Remix Plus (RemixProjGroup/dxvk-remix) at 8086a7a1528:
// src/dxvk/rtx_render/rtx_fork_pom_cone_map.{h,cpp}, where the cones are made
// on the GPU; here they are made on the CPU (scene/relief_cones.h) (MIT;
// LICENSE-sccr.txt).
#pragma once
#include "scene/types.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace remix::scene::relief {
  // rtx.displacement.* as the registry needs it.
  struct Settings {
    bool enabled = false;    // rtx.displacement.mode is not Off
    bool cones = true;       // coneMap.enable: without it the height map is sampled as is
    bool coarseOnly = false; // coneMap.quality = CoarseOnly
    uint32_t maxResolution = 4096, nearRadius = 2, raySteps = 4;
    bool diskCache = true;
    std::filesystem::path cacheDirectory; // empty: defaultCacheDirectory()
    uint64_t cacheMaxBytes = uint64_t(1024) << 20;
    bool operator==(const Settings &) const = default;
  };
  // <REMIX_CONFIG_DIR or ./openremix>/cache/relief_cones.
  std::filesystem::path defaultCacheDirectory();
  // Deletes the oldest files of a cone cache folder until the rest fit.
  void trimCache(const std::filesystem::path &directory, uint64_t maxBytes);

  // The fields of the height maps of displaced materials, by source texture.
  // A field is a texture whose R is the height (every mip, from the source)
  // and whose G at mip 0 is the square root of the relaxed cone ratio (UV per
  // unit of depth), rounded down to the texture's precision
  // (scene/relief_cones.h); G = 0 means "no cone, take a linear step". Float
  // sources give an RGBA32F field with cones in steps of 1/65535. Every other
  // source gives a BC5 field, a quarter of RGBA8 on the GPU and released on
  // the CPU once uploaded like any block-compressed texture: the heights of a
  // BC4 or BC5 source are its own blocks, any other's are encoded as BC4, and
  // the cones are made from the heights as the blocks decode. A cone takes the
  // greatest of its block's eight values that is not above it.
  //
  // A map of up to immediateTexels gets, at once: its cones from the disk
  // cache; or, for one 64x64 tile or less, its full cones; or coarse cones
  // (square power-of-two maps); or none. A larger one is sampled as it is,
  // without cones, until the background thread has made the same for it: a
  // 4096x4096 map takes a third of a second, and a level has a hundred.
  // Full cones are then made by the background thread, published by
  // collect() as a new texture (materials using the old one are re-created,
  // NativeResources::refreshRelief) and written to the disk cache. Maps wider
  // or taller than maxResolution, dynamic textures, block-compressed textures
  // whose payload is gone and every map without `cones` use the height map
  // itself, without cones. Not thread safe: one thread (the API thread) calls
  // everything but the destructor's join.
  class Maps {
  public:
    struct Field {
      std::shared_ptr<Texture> texture; // null while disabled
      bool cones = false;               // G holds cones (texture is a derived field)
      bool operator==(const Field &) const = default;
    };
    struct Progress {
      uint32_t maps = 0, full = 0, coarse = 0, pending = 0;
      uint64_t bytes = 0; // derived fields, every level
    };
    Maps();
    ~Maps();
    Maps(const Maps &) = delete;
    Maps &operator=(const Maps &) = delete;

    // True when fields change: every material's field must be resolved again.
    bool configure(const Settings &settings);
    const Settings &settings() const { return m_settings; }
    Field field(const std::shared_ptr<Texture> &height);
    // Publishes finished cones; true when a field changed. Also drops maps
    // whose source is gone.
    bool collect();
    Progress progress() const;
    // Every cone of every field is conservative (coarse cones, or generated
    // without a ray walk): shell-traced self-shadows may take cone steps.
    bool conservative() const;
    // Blocks until no generation is queued or running (tests).
    void wait();

    // Bumped when the cone kernel changes what it computes: part of the disk
    // cache key.
    static constexpr uint32_t kernelVersion = 2;
    // A map of more texels gets its field from the background thread (see
    // the class comment): the thread that asks for it is the game's frame.
    static constexpr size_t immediateTexels = 512 * 512;

  private:
    struct Job;
    struct Entry {
      std::weak_ptr<Texture> source;
      Field field;
      bool full = false;
      std::shared_ptr<Job> job;
    };
    Entry make(const std::shared_ptr<Texture> &height);
    void queue(const std::shared_ptr<Job> &job);
    void cancelAll();
    void work();

    Settings m_settings;
    std::unordered_map<const Texture *, Entry> m_entries;
    std::mutex m_mutex;
    std::condition_variable m_wake, m_idle;
    std::deque<std::shared_ptr<Job>> m_queue;
    bool m_running = false, m_stop = false;
    std::thread m_thread;
  };
} // namespace remix::scene::relief
