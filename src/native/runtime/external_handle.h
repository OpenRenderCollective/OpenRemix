#pragma once
// The rules of remix_external_ext.h that need no graphics API.
#include <remix/remix_external_ext.h>

#include <algorithm>
#include <string>

namespace remix::external {
  // Why handles of this type (remixapi_ExternalHandleTypeEXT) cannot be
  // opened; empty: they can.
  inline std::string handleProblem(uint32_t type) {
    if (type == REMIXAPI_EXTERNAL_HANDLE_D3D11_EXT)
      return {};
    return "handles of type " + std::to_string(type) + " are not supported, only Direct3D 11's (handleType 0)";
  }
  // What tells one graphics card from another; all zero: not known.
  struct Card {
    uint8_t luid[8] = {}, uuid[16] = {};
  };
  template <size_t count> bool given(const uint8_t (&id)[count]) {
    return std::any_of(id, id + count, [](uint8_t b) { return b != 0; });
  }
  inline bool given(const Card &card) { return given(card.luid) || given(card.uuid); }
  // Every id both know is equal, and there is one.
  inline bool same(const Card &a, const Card &b) {
    const bool luid = given(a.luid) && given(b.luid), uuid = given(a.uuid) && given(b.uuid);
    return (luid || uuid) && (!luid || std::equal(a.luid, a.luid + 8, b.luid)) &&
           (!uuid || std::equal(a.uuid, a.uuid + 16, b.uuid));
  }
} // namespace remix::external
