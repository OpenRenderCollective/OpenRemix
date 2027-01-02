#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace remix::ui {
  // The free camera's files on disk. Names are UTF-8.
  struct CameraFiles {
    std::filesystem::path base; // the executable's folder
    std::string option;         // rtx.freeCam.folder, relative to base; empty: CameraPaths in data
    std::filesystem::path data; // the profiles' folder (config::Profiles::defaultDirectory)

    // Where files are written.
    std::filesystem::path folder() const;
    std::string folderName() const;
    // Without an option, files are also found in CameraPaths beside the
    // executable, where Remix Plus keeps them. Nothing is written there.
    // The names of the files with this extension (".campath"), sorted and without it.
    std::vector<std::string> list(const char *extension) const;
    bool exists(const std::string &name) const;
    // False: the file does not exist or cannot be read.
    bool read(const std::string &name, std::string &text) const;
    // Replaces the file only once the new one is complete. Makes the folder when it is missing.
    bool write(const std::string &name, const std::string &text) const;
    // The name without what a file name cannot hold.
    static std::string cleanName(const std::string &name);

  private:
    // The folders files are read from, the one that counts first.
    std::vector<std::filesystem::path> folders() const;
    // The file, or where it would be written if there is none.
    std::filesystem::path find(const std::string &name) const;
  };
} // namespace remix::ui
