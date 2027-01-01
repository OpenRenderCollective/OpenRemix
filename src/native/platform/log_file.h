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
    bool open(const std::filesystem::path &path); // empties it
    bool write(uint64_t at, const char *text, size_t size);
    void close();

  private:
    intptr_t m_file = -1;
  };
} // namespace remix
