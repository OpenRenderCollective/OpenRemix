#pragma once
// The rules of remix_external_ext.h that need no graphics API.
#include <remix/remix_external_ext.h>

#include <string>

namespace remix::external {
  // Why handles of this type (remixapi_ExternalHandleTypeEXT) cannot be
  // opened; empty: they can.
  inline std::string handleProblem(uint32_t type) {
    if (type == REMIXAPI_EXTERNAL_HANDLE_D3D11_EXT)
      return {};
    return "handles of type " + std::to_string(type) + " are not supported, only Direct3D 11's (handleType 0)";
  }
} // namespace remix::external
