#pragma once
#include "scene/types.h"
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <thread>
#include <vector>

namespace remix::scene {
  // File textures of the host's materials, read on background threads
  // ("rtx.native.scene.streamTextures"). A material is made at once with small
  // stand-ins (loadTexturePreview); NativeResources::serviceTextureStream
  // replaces each by its whole texture a few megabytes a frame.
  class TextureStream {
  public:
    struct Item {
      std::filesystem::path path;
      std::shared_ptr<Texture> standIn;
      std::shared_ptr<Texture> texture; // null: it could not be read
    };
    // A stand-in's longest edge.
    static constexpr uint32_t standInEdge = 64;
    explicit TextureStream(std::filesystem::path folderList = {}); // readFolders
    ~TextureStream();
    TextureStream(const TextureStream &) = delete;
    TextureStream &operator=(const TextureStream &) = delete;
    void add(const std::filesystem::path &path, const std::shared_ptr<Texture> &standIn);
    // Reading ahead, for a game with a folder for each thing it loads (a car, a
    // character): the first texture named from a folder has the readers read the
    // stand-ins of its others, as one took a millisecond and more of the game's
    // own thread. folderList: a text file with the folders of the last runs, one
    // a line, the latest first, which are read at once, before a material names
    // one of their textures. Empty: no folder is read and nothing is kept, right
    // for a game with all its textures in one folder.
    // ("rtx.native.scene.streamTextureFolders".)
    void readFolders(std::filesystem::path folderList);
    // The stand-in of a file. One that a reader has begun is waited for, not
    // read twice.
    Pixels standIn(const std::filesystem::path &path);
    // Stand-ins that the next calls of standIn ask for (one material's): read
    // side by side, before any folder's.
    void prepare(const std::vector<std::filesystem::path> &paths);
    // Finished ones, oldest first: at least one if there is any, and no more
    // than `bytes` of CPU data past it. Nor more than a fifteenth of all that
    // wait, but takeAtLeast of them: each also makes its materials anew, and fifty
    // small ones at once took 7 ms of a frame. Their stand-ins show
    // a few frames longer.
    static constexpr size_t takeAtLeast = 12;
    std::vector<Item> take(uint64_t bytes);
    // Stand-ins kept for the materials to come.
    size_t standInsRead() const;
    // Neither waiting, being read nor waiting to be taken.
    bool idle() const;
    // A whole texture from its file, ready to be published.
    static std::shared_ptr<Texture> load(const std::filesystem::path &path);

  private:
    struct Job {
      std::filesystem::path path;
      std::weak_ptr<Texture> standIn; // gone with the last material using it: nothing to read for
    };
    void work();
    // The readers: the stand-ins of prepare first, then the folders' files.
    void read();
    void startReaders();
    void list(const std::filesystem::path &folder);
    void loadFolders(const std::filesystem::path &list);
    void saveFolders();
    static Pixels readStandIn(const std::filesystem::path &path);
    static bool fitsStandIn(const Pixels &pixels) {
      return pixels.width <= standInEdge && pixels.height <= standInEdge;
    }
    static constexpr size_t folderLimit = 8192; // files read ahead, about 22 KB each
    static constexpr size_t rememberedFolders = 8;
    std::filesystem::path folderList;              // empty: not reading ahead
    std::set<std::filesystem::path> folders;       // listed or waiting to be
    std::vector<std::filesystem::path> remembered; // those a material used in the last runs, latest first
    std::unordered_map<std::filesystem::path, Pixels> ahead;
    std::set<std::filesystem::path> reading;  // stand-ins being read, by a reader or by standIn
    std::deque<std::filesystem::path> wanted; // prepare's
    std::deque<std::filesystem::path> unlisted, files;
    std::set<std::filesystem::path> used; // folders a material named in this run
    bool foldersAsked = false, foldersLoaded = false, foldersChanged = false;
    std::mutex saveMutex; // taken before mutex
    std::condition_variable readerWake, readerDone;
    std::vector<std::thread> readers;
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> jobs;
    std::deque<Item> done;
    unsigned loading = 0;
    bool stop = false;
    std::vector<std::thread> threads;
  };
} // namespace remix::scene
