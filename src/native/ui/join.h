#pragma once
#include <sstream>
#include <string>

namespace remix::ui {
  // The parts as one text.
  template <typename... Parts> std::string join(const Parts &...parts) {
    std::ostringstream text;
    (text << ... << parts);
    return text.str();
  }
} // namespace remix::ui
