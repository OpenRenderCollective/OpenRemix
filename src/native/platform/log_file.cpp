#include "platform/log_file.h"
#include <algorithm>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace remix {
  bool LogFile::open(const std::filesystem::path &path, uint64_t *end) {
    close();
#if defined(_WIN32)
    m_file = reinterpret_cast<intptr_t>(CreateFileW(path.c_str(), GENERIC_WRITE,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                                    end ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size{};
    if (m_file != -1 && end)
      *end = GetFileSizeEx(reinterpret_cast<HANDLE>(m_file), &size) ? uint64_t(size.QuadPart) : 0;
#else
    m_file = ::open(path.c_str(), O_WRONLY | O_CREAT | (end ? 0 : O_TRUNC) | O_CLOEXEC, 0644);
    if (m_file != -1 && end)
      *end = uint64_t(std::max<off_t>(0, ::lseek(int(m_file), 0, SEEK_END)));
#endif
    return m_file != -1;
  }
  bool LogFile::write(uint64_t at, const char *text, size_t size) {
    while (size) {
#if defined(_WIN32)
      OVERLAPPED place{};
      place.Offset = DWORD(at);
      place.OffsetHigh = DWORD(at >> 32);
      DWORD written = 0;
      if (!WriteFile(reinterpret_cast<HANDLE>(m_file), text, DWORD(std::min<size_t>(size, 1u << 30)), &written,
                     &place) ||
          !written)
        return false;
#else
      const auto written = ::pwrite(int(m_file), text, size, off_t(at));
      if (written <= 0)
        return false;
#endif
      at += uint64_t(written);
      text += written;
      size -= size_t(written);
    }
    return true;
  }
  void LogFile::close() {
    if (m_file == -1)
      return;
#if defined(_WIN32)
    CloseHandle(reinterpret_cast<HANDLE>(m_file));
#else
    ::close(int(m_file));
#endif
    m_file = -1;
  }
} // namespace remix
