#pragma once
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace remix::usd {
  // Reads CBOR where it lies: a mod cache's table of instances (hundreds of
  // megabytes for a track with a million plants) took several times its size
  // and seconds as a Json tree. Definite lengths only, as the cache writes
  // them; throws on anything else, and past the end.
  class CborReader {
  public:
    CborReader(const uint8_t *begin, const uint8_t *end) : m_at(begin), m_end(end) {}
    const uint8_t *position() const { return m_at; }
    uint64_t map() { return expect(5); }
    uint64_t array() { return expect(4); }
    uint64_t number() { return expect(0); }
    bool atNumber() const { return m_at < m_end && *m_at >> 5 == 0; }
    std::string_view text() {
      const uint64_t size = expect(3);
      const auto *begin = take(size);
      return {reinterpret_cast<const char *>(begin), size_t(size)};
    }
    bool boolean() {
      const uint8_t byte = *take(1);
      if (byte != 0xf4 && byte != 0xf5)
        fail();
      return byte == 0xf5;
    }
    float real() {
      const uint8_t byte = *take(1);
      if (byte == 0xfa)
        return std::bit_cast<float>(uint32_t(bigEndian(4)));
      if (byte == 0xfb)
        return float(std::bit_cast<double>(bigEndian(8)));
      fail();
    }
    // Past the next value, whatever it is.
    void skip(int depth = 0) {
      if (depth > 64)
        fail();
      uint8_t major;
      const uint64_t n = head(major);
      if (major == 2 || major == 3)
        take(n);
      else if (major == 4)
        for (uint64_t i = 0; i < n; ++i)
          skip(depth + 1);
      else if (major == 5)
        for (uint64_t i = 0; i < n; ++i) {
          skip(depth + 1);
          skip(depth + 1);
        }
      else if (major == 6)
        skip(depth + 1);
    }

  private:
    [[noreturn]] static void fail() { throw std::runtime_error("Unexpected CBOR"); }
    const uint8_t *take(uint64_t size) {
      if (size > uint64_t(m_end - m_at))
        fail();
      const auto *begin = m_at;
      m_at += size;
      return begin;
    }
    uint64_t bigEndian(int bytes) {
      const auto *from = take(uint64_t(bytes));
      uint64_t value = 0;
      for (int i = 0; i < bytes; ++i)
        value = value << 8 | from[i];
      return value;
    }
    // A value's type and its number: itself, a length, or a float's bits.
    uint64_t head(uint8_t &major) {
      const uint8_t byte = *take(1), low = byte & 31;
      major = byte >> 5;
      if (low < 24)
        return low;
      if (low > 27)
        fail();
      return bigEndian(1 << (low - 24));
    }
    uint64_t expect(uint8_t wanted) {
      uint8_t major;
      const uint64_t n = head(major);
      if (major != wanted)
        fail();
      return n;
    }
    const uint8_t *m_at, *m_end;
  };
} // namespace remix::usd
