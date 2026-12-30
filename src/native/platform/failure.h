#pragma once
#include <cstdint>
#include <source_location>
#include <vulkan/vulkan.h>

// Where a Vulkan result was last thrown on this thread: the result alone does
// not tell which of hundreds of calls (or limits of our own) ended rendering.
namespace remix::platform {
  struct Failure {
    std::source_location where;
    bool known = false;
    uint64_t count = 0, limit = 0; // of a limit passed (limit 0: none)
  };
  inline Failure &lastFailure() {
    static thread_local Failure failure;
    return failure;
  }
  [[noreturn]] inline void raise(VkResult result, std::source_location where = std::source_location::current()) {
    lastFailure() = {where, true};
    throw result;
  }
  // Something there is `count` of, where `limit` are allowed.
  [[noreturn]] inline void raiseLimit(uint64_t count, uint64_t limit,
                                      std::source_location where = std::source_location::current()) {
    lastFailure() = {where, true, count, limit};
    throw VK_ERROR_TOO_MANY_OBJECTS;
  }
} // namespace remix::platform
