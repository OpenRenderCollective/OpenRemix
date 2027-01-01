#pragma once
// How structure builds share scratch memory. No Vulkan: tests use it directly.
#include <cstdint>
#include <utility>
#include <vector>

namespace remix::trace {
  // Where each of one command buffer's structure builds takes its scratch.
  // Builds share a batch while their sum stays within the limit; the next batch
  // starts at 0 again, after a barrier. Without a limit a level's loading frame
  // had the scratch of every mesh at once, and it was kept (offset 0 begins a
  // batch: sizes are never 0).
  struct ScratchBatch {
    uint64_t offset = 0;
  };
  constexpr uint64_t scratchLimit = 64ull << 20;
  inline std::pair<std::vector<ScratchBatch>, uint64_t> scratchBatches(const std::vector<uint64_t> &sizes,
                                                                       uint64_t limit = scratchLimit) {
    std::vector<ScratchBatch> out;
    out.reserve(sizes.size());
    uint64_t at = 0, most = 0;
    for (const uint64_t size : sizes) {
      if (at && at + size > limit)
        at = 0;
      out.push_back({at});
      at += size;
      most = at > most ? at : most;
    }
    return {std::move(out), most};
  }
} // namespace remix::trace
