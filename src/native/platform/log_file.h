#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace remix {
  // A file written at given places, straight to the system: what is written
  // stays when the program dies, and write needs no memory from the heap.
  class LogFile {
  public:
    LogFile() = default;
    ~LogFile() { close(); }
    LogFile(const LogFile &) = delete;
    LogFile &operator=(const LogFile &) = delete;
    // Empties it, unless the end is to be kept: then that is where to go on.
    bool open(const std::filesystem::path &path, uint64_t *end = nullptr);
    bool write(uint64_t at, const char *text, size_t size);
    void close();

  private:
    intptr_t m_file = -1;
  };
} // namespace remix
