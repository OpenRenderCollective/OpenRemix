#include "scene/texture_stream.h"
#include "scene/images.h"
#include <algorithm>
#include <fstream>
#include <string>
#include <utility>

namespace remix::scene {
  std::shared_ptr<Texture> TextureStream::load(const std::filesystem::path &path) {
    auto texture = std::make_shared<Texture>();
    texture->pixels = loadTexture(path);
    generateMips(texture->pixels);
    texture->hash = texture->fingerprint();
    (void)texture->cutout();
    texture->cpuBytesCached.store(texture->pixels.cpuBytes(), std::memory_order_relaxed);
    return texture;
  }
  TextureStream::~TextureStream() {
    {
      std::lock_guard lock(mutex);
      stop = true;
      jobs.clear();
    }
    wake.notify_all();
    readerWake.notify_all();
    for (auto &thread : threads)
      thread.join();
    for (auto &thread : readers)
      thread.join();
    if (foldersChanged && foldersLoaded)
      saveFolders();
  }
  TextureStream::TextureStream(std::filesystem::path folderList) { readFolders(std::move(folderList)); }
  void TextureStream::readFolders(std::filesystem::path list) {
    {
      std::lock_guard lock(mutex);
      folderList = std::move(list);
      if (folderList.empty()) {
        // (Turned on again, it starts anew.)
        unlisted.clear();
        files.clear();
        folders.clear();
        used.clear();
        foldersAsked = foldersLoaded = false;
        return;
      }
    }
    startReaders();
    readerWake.notify_one();
  }
  void TextureStream::startReaders() {
    // A folder of 2,400 textures takes one thread two seconds and more.
    const auto count = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
    while (readers.size() < count)
      readers.emplace_back([this] { read(); });
  }
  Pixels TextureStream::readStandIn(const std::filesystem::path &path) {
    auto pixels = loadTexturePreview(path, standInEdge);
    generateMips(pixels);
    return pixels;
  }
  Pixels TextureStream::standIn(const std::filesystem::path &path) {
    // Its own blocks: an upload to the graphics card empties them.
    const auto copy = [](const Pixels &source) {
      auto pixels = source;
      if (pixels.compressed)
        pixels.compressed = std::make_shared<CompressedPixels>(*pixels.compressed);
      return pixels;
    };
    startReaders();
    std::unique_lock lock(mutex);
    if (!folderList.empty()) {
      const auto folder = path.parent_path();
      if (used.insert(folder).second && (remembered.empty() || remembered.front() != folder)) {
        std::erase(remembered, folder);
        remembered.insert(remembered.begin(), folder);
        foldersChanged = true;
        readerWake.notify_one();
      }
      if (folders.insert(folder).second) {
        unlisted.push_back(folder);
        readerWake.notify_one();
      }
    }
    readerDone.wait(lock, [&] { return !reading.contains(path); });
    if (const auto found = ahead.find(path); found != ahead.end())
      return copy(found->second);
    reading.insert(path);
    lock.unlock();
    struct Done {
      TextureStream &stream;
      const std::filesystem::path &path;
      ~Done() {
        {
          std::lock_guard lock(stream.mutex);
          stream.reading.erase(path);
        }
        stream.readerDone.notify_all();
      }
    } done{*this, path};
    auto pixels = readStandIn(path);
    if (fitsStandIn(pixels)) {
      auto kept = copy(pixels);
      lock.lock();
      if (ahead.size() < folderLimit)
        ahead.emplace(path, std::move(kept));
      lock.unlock();
    }
    return pixels;
  }
  void TextureStream::prepare(const std::vector<std::filesystem::path> &paths) {
    startReaders();
    {
      std::lock_guard lock(mutex);
      for (const auto &path : paths)
        if (!ahead.contains(path) && !reading.contains(path))
          wanted.push_back(path);
      if (wanted.empty())
        return;
    }
    readerWake.notify_all();
  }
  void TextureStream::read() {
    std::unique_lock lock(mutex);
    for (;;) {
      readerWake.wait(lock, [&] {
        return stop || (!foldersAsked && !folderList.empty()) || (foldersChanged && foldersLoaded) || !wanted.empty() ||
               !unlisted.empty() || !files.empty();
      });
      if (stop)
        return;
      if (!foldersAsked && !folderList.empty()) {
        foldersAsked = true;
        const auto list = folderList;
        lock.unlock();
        loadFolders(list);
        lock.lock();
        foldersLoaded = true; // from here on the list may be written
        continue;
      }
      if (wanted.empty() && !unlisted.empty()) {
        const auto folder = std::move(unlisted.front());
        unlisted.pop_front();
        lock.unlock();
        list(folder);
        lock.lock();
        continue;
      }
      if (wanted.empty() && files.empty()) {
        foldersChanged = false;
        lock.unlock();
        saveFolders();
        lock.lock();
        continue;
      }
      auto &queue = wanted.empty() ? files : wanted;
      const auto path = std::move(queue.front());
      queue.pop_front();
      if (ahead.size() >= folderLimit) {
        // (The material that names it reads it.)
        wanted.clear();
        files.clear();
        continue;
      }
      if (ahead.contains(path) || !reading.insert(path).second)
        continue;
      lock.unlock();
      Pixels pixels;
      bool usable = false;
      try {
        pixels = readStandIn(path);
        // (A file without small levels comes back whole: not kept.)
        usable = fitsStandIn(pixels);
      } catch (...) {
        // Not a texture this reads: the material that names it says so.
      }
      lock.lock();
      if (usable)
        ahead.emplace(path, std::move(pixels));
      reading.erase(path);
      readerDone.notify_all();
    }
  }
  void TextureStream::list(const std::filesystem::path &folder) {
    std::vector<std::filesystem::path> found;
    std::error_code error;
    for (std::filesystem::directory_iterator at(folder, error), end; !error && at != end && found.size() < folderLimit;
         at.increment(error))
      if (auto path = at->path().lexically_normal(); path.extension() == ".dds")
        found.push_back(std::move(path));
    {
      std::lock_guard lock(mutex);
      if (folderList.empty()) // turned off meanwhile
        return;
      for (auto &path : found)
        files.push_back(std::move(path));
    }
    readerWake.notify_all();
  }
  void TextureStream::loadFolders(const std::filesystem::path &list) {
    std::vector<std::filesystem::path> known;
    std::ifstream in(list);
    for (std::string line; known.size() < rememberedFolders && std::getline(in, line);)
      if (!line.empty())
        known.push_back(std::filesystem::path(std::u8string(line.begin(), line.end())));
    {
      std::lock_guard lock(mutex);
      for (auto &folder : known) {
        if (std::find(remembered.begin(), remembered.end(), folder) == remembered.end())
          remembered.push_back(folder);
        if (folders.insert(folder).second)
          unlisted.push_back(std::move(folder));
      }
    }
    readerWake.notify_all();
  }
  void TextureStream::saveFolders() {
    std::lock_guard saving(saveMutex);
    std::filesystem::path list;
    std::string text;
    {
      std::lock_guard lock(mutex);
      if (folderList.empty())
        return;
      list = folderList;
      if (remembered.size() > rememberedFolders)
        remembered.resize(rememberedFolders);
      for (const auto &folder : remembered) {
        const auto name = folder.u8string();
        text.append(name.begin(), name.end()).push_back('\n');
      }
    }
    std::error_code error;
    std::filesystem::create_directories(list.parent_path(), error);
    // A list that can't be written only costs the next run its head start.
    std::ofstream(list, std::ios::binary | std::ios::trunc) << text;
  }
  void TextureStream::add(const std::filesystem::path &path, const std::shared_ptr<Texture> &standIn) {
    {
      std::lock_guard lock(mutex);
      jobs.push_back({path, standIn});
    }
    // Two: reading and hashing keep up with a level's textures without taking
    // the cores the frame's own threads use.
    while (threads.size() < 2)
      threads.emplace_back([this] { work(); });
    wake.notify_one();
  }
  std::vector<TextureStream::Item> TextureStream::take(uint64_t bytes) {
    std::vector<Item> result;
    std::lock_guard lock(mutex);
    const size_t most = std::max(takeAtLeast, (done.size() + 14) / 15);
    while (!done.empty() && result.size() < most) {
      const auto &next = done.front();
      const uint64_t size = next.texture ? next.texture->cpuBytesCached.load(std::memory_order_relaxed) : 0;
      if (!result.empty() && size > bytes)
        break;
      bytes -= std::min(bytes, size);
      result.push_back(std::move(done.front()));
      done.pop_front();
    }
    return result;
  }
  size_t TextureStream::standInsRead() const {
    std::lock_guard lock(mutex);
    return ahead.size();
  }
  bool TextureStream::idle() const {
    std::lock_guard lock(mutex);
    return jobs.empty() && done.empty() && !loading;
  }
  void TextureStream::work() {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(mutex);
        wake.wait(lock, [&] { return stop || !jobs.empty(); });
        if (stop)
          return;
        job = std::move(jobs.front());
        jobs.pop_front();
        ++loading;
      }
      Item item{job.path, nullptr, nullptr};
      if (!job.standIn.expired())
        try {
          item.texture = load(job.path);
        } catch (...) {
          // Unreadable past its small levels: the stand-in stays.
        }
      item.standIn = job.standIn.lock();
      std::lock_guard lock(mutex);
      --loading;
      if (item.standIn)
        done.push_back(std::move(item));
    }
  }
} // namespace remix::scene
