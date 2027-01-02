/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include "ui/camera_files.h"
#include "platform/utf8_path.h"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <string_view>

namespace remix::ui {
  namespace {
    constexpr const char *standardFolder = "CameraPaths";
    constexpr uintmax_t maxFileSize = 64 * 1024 * 1024;

    std::string textOf(const std::filesystem::path &path) {
      const auto text = path.u8string();
      return {text.begin(), text.end()};
    }
  } // namespace

  std::filesystem::path CameraFiles::folder() const {
    if (option.empty())
      return (data / standardFolder).lexically_normal();
    const auto path = utf8Path(option);
    return (path.is_relative() ? base / path : path).lexically_normal();
  }

  std::vector<std::filesystem::path> CameraFiles::folders() const {
    std::vector<std::filesystem::path> result{folder()};
    if (option.empty())
      result.push_back((base / standardFolder).lexically_normal());
    return result;
  }

  std::filesystem::path CameraFiles::find(const std::string &name) const {
    const auto file = utf8Path(name);
    for (const auto &folder : folders())
      if (std::error_code error; std::filesystem::exists(folder / file, error))
        return folder / file;
    return folder() / file;
  }

  std::string CameraFiles::folderName() const { return textOf(folder()); }

  std::vector<std::string> CameraFiles::list(const char *extension) const {
    std::vector<std::string> names;
    std::error_code error;
    for (const auto &folder : folders())
      for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code typeError;
        if (it->path().extension() == extension && it->is_regular_file(typeError))
          names.push_back(textOf(it->path().stem()));
      }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
  }

  bool CameraFiles::exists(const std::string &name) const {
    std::error_code error;
    return std::filesystem::exists(find(name), error);
  }

  bool CameraFiles::read(const std::string &name, std::string &text) const {
    const auto path = find(name);
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > maxFileSize)
      return false;
    std::ifstream file(path, std::ios::binary);
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return file.good() || file.eof();
  }

  bool CameraFiles::write(const std::string &name, const std::string &text) const {
    const auto path = folder() / utf8Path(name);
    auto temporary = path;
    temporary += ".new";
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    {
      std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
      file.write(text.data(), std::streamsize(text.size()));
      file.close();
      if (!file) {
        std::filesystem::remove(temporary, error);
        return false;
      }
    }
    std::filesystem::rename(temporary, path, error);
    if (!error)
      return true;
    std::filesystem::remove(temporary, error);
    return false;
  }

  std::string CameraFiles::cleanName(const std::string &name) {
    std::string result;
    for (const char c : name)
      result += static_cast<unsigned char>(c) < 32 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos
                    ? '_'
                    : c;
    // Windows drops dots and spaces at the end of a name.
    while (!result.empty() && (result.back() == '.' || result.back() == ' '))
      result.pop_back();
    return result;
  }
} // namespace remix::ui
