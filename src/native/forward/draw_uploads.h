#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace remix::forward {
  struct DrawUploadStamp {
    uint64_t version = 0;
    uint32_t instance = 0, surface = 0;
    uint32_t materialFlags = 0;
    bool empty = false;

    bool operator==(const DrawUploadStamp &) const = default;
    bool reusable() const { return version != 0 || empty; }
  };

  // The two stamp lists refer to rows of the same fenced buffer. Dynamic
  // records and untracked rows always upload. Adjacent changes share one copy.
  template <typename Copy>
  void forEachDrawUpload(size_t count, std::span<const DrawUploadStamp> current,
                         std::span<const DrawUploadStamp> previous, Copy copy) {
    const auto unchanged = [&](size_t index) {
      return index < current.size() && index < previous.size() &&
             current[index].reusable() && current[index] == previous[index];
    };
    for (size_t index = 0; index < count;) {
      if (unchanged(index)) {
        ++index;
        continue;
      }
      const size_t first = index++;
      while (index < count && !unchanged(index)) ++index;
      copy(first, index - first);
    }
  }
} // namespace remix::forward
