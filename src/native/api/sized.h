#pragma once
// Structures that begin with their own size, so that fields can be added at
// the end: a host may be built against an older or a newer header than this.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

// How long a structure's first version is, by the last field it had. Stays as
// it is when fields are added.
#define REMIX_FIRST_SIZE(Type, last) (offsetof(Type, last) + sizeof(Type::last))

namespace remix::api {
  // What a host gave, in full: fields it does not know are zero, fields only
  // it knows are left out. False: none, or shorter than the first version.
  template <typename T> bool readSized(const T *in, size_t first, T &out) {
    out = {};
    if (!in || in->structSize < first)
      return false;
    std::memcpy(&out, in, std::min<size_t>(in->structSize, sizeof(T)));
    return true;
  }
  // The other way round, for an answer: only what the host has room for, and
  // its structSize stays.
  template <typename T> void writeSized(const T &in, T &out) {
    const uint32_t size = out.structSize;
    std::memcpy(&out, &in, std::min<size_t>(size, sizeof(T)));
    out.structSize = size;
  }
} // namespace remix::api
