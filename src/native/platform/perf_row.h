#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

namespace remix::perf {
  // What was not measured. A row writes it as "n/a", never as 0.
  inline constexpr double notKnown = std::numeric_limits<double>::quiet_NaN();
  inline double knownIf(bool known, double value) { return known ? value : notKnown; }

  // One line of the log: "[Tag] key=value key="a text"". The unit is part of
  // the key (Ms, MiB, Percent). In a text, " and \ have a \ before them.
  class Row {
  public:
    explicit Row(std::string_view tag) : m_text("[" + std::string(tag) + "]") {}
    Row &text(std::string_view key, std::string_view value) {
      begin(key);
      bool plain = !value.empty();
      for (const char c : value)
        plain = plain && ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' ||
                          c == '_' || c == '-' || c == '/');
      if (plain) {
        m_text += value;
        return *this;
      }
      m_text += '"';
      for (const char c : value) {
        if (c == '"' || c == '\\')
          m_text += '\\';
        m_text += static_cast<unsigned char>(c) < ' ' ? ' ' : c;
      }
      m_text += '"';
      return *this;
    }
    Row &number(std::string_view key, double value, int digits = 2) {
      begin(key);
      if (!std::isfinite(value)) {
        m_text += "n/a";
        return *this;
      }
      char text[64];
      std::snprintf(text, sizeof(text), "%.*f", digits, value);
      m_text += std::string_view(text) == "-0.00" ? "0.00" : text;
      return *this;
    }
    Row &count(std::string_view key, uint64_t value) {
      begin(key);
      m_text += std::to_string(value);
      return *this;
    }
    Row &yes(std::string_view key, bool value) { return text(key, value ? "yes" : "no"); }
    const std::string &line() const { return m_text; }
    operator std::string() const { return m_text; }

  private:
    void begin(std::string_view key) {
      m_text += ' ';
      m_text += key;
      m_text += '=';
    }
    std::string m_text;
  };
} // namespace remix::perf
