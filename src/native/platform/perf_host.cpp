#include "platform/perf_host.h"
#include "platform/perf_log.h"
#include "platform/perf_zones.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>

namespace remix::perf::host {
  namespace {
    constexpr size_t nameSize = 64, names = 1024, mostNames = 768;
    struct Name {
      std::atomic<uint32_t> state{0};   // 0: free, 1: being written, 2: there
      std::atomic<uint64_t> counted{0}; // on threads that make no frames, since the last one
      std::atomic<bool> counts{false};  // is in `counters`
      char text[nameSize];
    };
    Name table[names];
    std::atomic<size_t> used{0};
    constexpr char others[] = "other parts of the host";
    std::array<std::atomic<Name *>, 128> counters{};
    std::atomic<size_t> counterCount{0};

    struct Open {
      const char *name = nullptr;
      uint32_t zone = 0; // on a thread that makes frames
      int64_t began = 0; // on any other
    };
    struct Stack {
      std::array<Open, 32> open;
      uint32_t depth = 0;
    };
    thread_local Stack stack;
  } // namespace

  bool isKept(const char *name) {
    const auto at = reinterpret_cast<uintptr_t>(name);
    return name == others ||
           (at >= reinterpret_cast<uintptr_t>(table) && at < reinterpret_cast<uintptr_t>(table + names));
  }

  const char *kept(const char *name) {
    if (!name || !*name)
      name = "a part without a name";
    size_t size = strnlen(name, nameSize - 1);
    while (size && (static_cast<unsigned char>(name[size]) & 0xC0) == 0x80) // not in the middle of a letter
      --size;
    size_t at = std::hash<std::string_view>{}({name, size}) % names;
    for (size_t tries = 0; tries < names; ++tries, at = (at + 1) % names) {
      auto &place = table[at];
      uint32_t state = place.state.load(std::memory_order_acquire);
      if (!state) {
        if (used.load(std::memory_order_relaxed) >= mostNames)
          break;
        if (place.state.compare_exchange_strong(state, 1, std::memory_order_acquire)) {
          used.fetch_add(1, std::memory_order_relaxed);
          std::memcpy(place.text, name, size);
          place.text[size] = 0;
          place.state.store(2, std::memory_order_release);
          return place.text;
        }
      }
      while (state == 1) // another thread copies these few letters
        state = place.state.load(std::memory_order_acquire);
      if (!std::strncmp(place.text, name, size) && !place.text[size])
        return place.text;
    }
    return others;
  }

  void begin(const char *name) {
    auto &s = stack;
    if (!on()) {
      s.depth = 0; // what was open when the log was switched off
      return;
    }
    if (s.depth++ >= s.open.size())
      return; // counted, so that the ends fit
    auto &open = s.open[s.depth - 1] = {};
    if (!zoneRecorder && s.depth > 1)
      return;
    open = {.name = kept(name)};
    if (zoneRecorder)
      open.zone = zoneRecorder->open(open.name, ticks());
    else
      open.began = now();
  }

  void end() {
    auto &s = stack;
    if (!s.depth || --s.depth >= s.open.size())
      return;
    const auto &open = s.open[s.depth];
    if (open.zone) {
      if (zoneRecorder)
        zoneRecorder->close(open.zone, ticks());
    } else if (open.began && on()) {
      Step step{.cause = Cause::Host, .began = open.began, .ended = now()};
      std::strncpy(step.detail, open.name, sizeof(step.detail) - 1);
      Timed::add(step);
    }
  }

  void count(const char *name, uint64_t value) {
    if (!on())
      return;
    const char *same = kept(name);
    if (zoneRecorder)
      return zoneRecorder->count(same, value);
    if (same == others)
      return;
    auto &place = table[size_t(same - table[0].text) / sizeof(Name)];
    place.counted.fetch_add(value, std::memory_order_relaxed);
    if (!place.counts.exchange(true, std::memory_order_relaxed))
      if (const size_t at = counterCount.fetch_add(1, std::memory_order_relaxed); at < counters.size())
        counters[at].store(&place, std::memory_order_release);
  }
  void takeCounts() {
    if (!zoneRecorder)
      return;
    for (size_t i = 0; i < std::min(counters.size(), counterCount.load(std::memory_order_relaxed)); ++i)
      if (auto *place = counters[i].load(std::memory_order_acquire))
        if (const uint64_t value = place->counted.exchange(0, std::memory_order_relaxed))
          zoneRecorder->count(place->text, value);
  }

  void mark(const char *text, bool section) {
    if (on())
      log().push(Note{std::string(text, strnlen(text, 500)), section ? Note::Section : Note::Mark});
  }
} // namespace remix::perf::host
