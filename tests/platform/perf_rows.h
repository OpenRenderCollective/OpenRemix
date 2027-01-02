#pragma once
#include <string>
#include <vector>

// Looking things up in the rows of a performance log.
namespace rows {
  inline bool has(const std::string &text, const std::string &part) { return text.find(part) != text.npos; }
  // The first row with this tag that has all of these parts; empty: none.
  inline std::string row(const std::vector<std::string> &lines, const std::string &tag,
                         const std::vector<std::string> &parts = {}) {
    for (const auto &line : lines) {
      bool all = line.starts_with("[" + tag + "]");
      for (const auto &part : parts)
        all = all && has(line, part);
      if (all)
        return line;
    }
    return {};
  }
  inline size_t count(const std::vector<std::string> &lines, const std::string &tag) {
    size_t out = 0;
    for (const auto &line : lines)
      out += line.starts_with("[" + tag + "]");
    return out;
  }
} // namespace rows
