#pragma once
#include "usd/submission.h"
#include <atomic>
#include <filesystem>
#include <optional>

namespace remix::usd {
  // What a mod's load makes of its USD, kept on disk so that the next start need
  // not parse it: <config directory>/cache/usd/<hash>.bin, by the mod's path and, for
  // a small mod.usda, what it says. A file is used only while its format, the
  // units and every file the mod depends on are as they were. OPENREMIX_USD_CACHE:
  // "0" turns it off; "always" also keeps what loads quickly. A file's
  // time says when it was last used (readModCache sets it: the file system may not
  // keep that), and those unused the longest go when all together pass a limit
  // (trimModCache).
  struct CachedMod {
    Snapshot snapshot;
    PreparedMeshes meshes;
  };
  // What a mod's load was made of: each file it depends on by time and size, a
  // small mod.usd* by what it says (a game may rewrite it with the same).
  using ModFiles = std::map<std::string, std::pair<int64_t, uint64_t>>;
  // Those files now; nothing when one was written since `loadStarted` (or just
  // before: file times are coarse), so that what was loaded may be older.
  std::optional<ModFiles> modFiles(const std::set<std::string> &dependencies,
                                   std::filesystem::file_time_type loadStarted);
  // Whether they are all as they were.
  bool unchanged(const ModFiles &files);
  // The folder of the files; empty when turned off.
  std::filesystem::path modCacheFolder();
  // Where a mod's file goes; empty when turned off.
  std::filesystem::path modCacheFile(const std::string &modPath);
  // The cached mod, or nothing if there is none it can use. Progress counts surfaces.
  std::optional<CachedMod> readModCache(const std::filesystem::path &file, double meters, uint32_t axis,
                                        Progress &progress);
  // What writeModCache needs, taken before the load's JSON and meshes move on.
  struct ModCacheWrite {
    std::filesystem::path file;
    std::vector<uint8_t> tables;
    std::vector<std::shared_ptr<scene::Surface>> surfaces;
    std::vector<size_t> offsets; // where in the tables each surface's place in the file goes
    uint64_t bytes = 0;          // of the surfaces; equal ones are stored once, so the file may hold less
  };
  // Nothing when a file it depends on changed since `loadStarted`: what was loaded
  // may not be what is on disk.
  std::optional<ModCacheWrite> prepareModCacheWrite(const std::filesystem::path &file, const Snapshot &snapshot,
                                                    const PreparedMeshes &meshes, double meters, uint32_t axis,
                                                    std::filesystem::file_time_type loadStarted);
  // Writes the file whole or not at all, then trims the others. Any thread. Leaves
  // it out if the disk is nearly full, it alone is over the limit (bytes, read
  // when needed) or `cancel` is set. Returns a line for the log, or nothing.
  std::string writeModCache(ModCacheWrite write, const std::atomic<bool> &cancel, const std::atomic<uint64_t> &limit);
  // Removes damaged files, files of older builds, what a crash left of a write,
  // and then the files unused the longest until all together take at most `limit`
  // bytes. Never `keep`, nor a file some program is reading or writing. Any
  // thread, and several programs at once. Returns a line for the log on what was
  // removed and why, or nothing.
  std::string trimModCache(const std::filesystem::path &folder, uint64_t limit, const std::filesystem::path &keep = {});
} // namespace remix::usd
