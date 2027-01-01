#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

namespace remix::usd {
  // Files' times and sizes, by path. An absent file has one too (no time, no
  // size): its appearing is a change.
  using Stamps = std::map<std::string, std::pair<std::filesystem::file_time_type, uintmax_t>>;
  // Whether a file changed under a load that began at `began`: `before` are the
  // stamps watched until then, `after` those of what the load read, taken as it
  // ended. The two name different files wherever a mod now has other layers,
  // which alone says nothing: a file known before must be as it was, a new one
  // not written since.
  inline bool changedDuringLoad(const Stamps &before, const Stamps &after, std::filesystem::file_time_type began) {
    auto known = before.begin();
    for (const auto &[path, stamp] : after) {
      while (known != before.end() && known->first < path)
        ++known;
      if (known != before.end() && known->first == path ? known->second != stamp : stamp.first > began)
        return true;
    }
    return false;
  }
} // namespace remix::usd
