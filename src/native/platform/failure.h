#pragma once
#include <source_location>
#include <vulkan/vulkan.h>

// Where a Vulkan result was last thrown on this thread: the result alone does
// not tell which of hundreds of calls (or limits of our own) ended rendering.
namespace remix::platform {
  struct Failure {
    std::source_location where;
    bool known = false;
  };
  inline Failure &lastFailure() {
    static thread_local Failure failure;
    return failure;
  }
  [[noreturn]] inline void raise(VkResult result, std::source_location where = std::source_location::current()) {
    lastFailure() = {where, true};
    throw result;
  }
} // namespace remix::platform
