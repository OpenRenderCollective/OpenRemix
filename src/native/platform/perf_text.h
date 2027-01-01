#pragma once
#include <cstdarg>
#include <cstdio>
#include <string>

namespace remix::perf {
#if defined(__clang__) || defined(__GNUC__)
  __attribute__((format(printf, 1, 2)))
#endif
  inline std::string format(const char *pattern, ...) {
    char text[1024];
    va_list values;
    va_start(values, pattern);
    std::vsnprintf(text, sizeof(text), pattern, values);
    va_end(values);
    return text;
  }
} // namespace remix::perf
