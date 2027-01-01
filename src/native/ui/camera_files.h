#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace remix::ui {
  // The free camera's files on disk. Names are UTF-8.
  struct CameraFiles {
    std::filesystem::path base; // the executable's folder
    std::string option;         // rtx.freeCam.folder; empty: CameraPaths

    std::filesystem::path folder() const;
    std::string folderName() const;
    // The names of the files with this extension (".campath"), sorted and without it.
    std::vector<std::string> list(const char *extension) const;
    bool exists(const std::string &name) const;
    // False: the file does not exist or cannot be read.
    bool read(const std::string &name, std::string &text) const;
    // Replaces the file only once the new one is complete. Makes the folder when it is missing.
    bool write(const std::string &name, const std::string &text) const;
    // The name without what a file name cannot hold.
    static std::string cleanName(const std::string &name);
  };
} // namespace remix::ui
