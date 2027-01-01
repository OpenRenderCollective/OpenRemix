#pragma once
#include "platform/perf_stats.h"
#include "platform/perf_zones.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// A frame's time by name: the consecutive parts every frame has, and inside
// them what the zones (perf_zones.h) recorded, as deep as those nest. The
// parts inside another one never add up to more than it; what they leave is
// "not named".
namespace remix::perf {
  // A frame's consecutive parts, in the order they are laid out.
  enum class Part : uint8_t {
    Requests, // development requests (timings.request and so on)
    Mutex,    // another thread is inside an OpenRemix call
    Wait,     // for the render thread's previous frame
    Setup,    // the rest of Present on the host's thread
    Sleep,
    Mods,
    After, // the host's own present callback
    Calls, // the game's other calls into OpenRemix
    Game,
    Scene,
    Fence,
    Rest, // the rest of the render thread's work
    Acquire,
    QueueLock,
    Record,
    Submit,
    Present,
    Presenter, // shown by frame generation's thread, after the render thread's part
    Count
  };
  inline constexpr size_t partCount = size_t(Part::Count);
  // As the log calls them. A zone of the same name is that part.
  inline constexpr const char *partNames[partCount] = {
      "a development request",
      "another thread inside an OpenRemix call",
      "waiting for the render thread",
      "preparing the frame in Present",
      "the low latency wait",
      "mods in Present",
      "the host's present callback",
      "the game's calls into OpenRemix",
      "the game itself",
      "scene preparation",
      "waiting for the card to finish an earlier frame",
      "the render thread between its steps",
      "waiting for a screen image",
      "waiting for the queue",
      "recording commands",
      "submitting to the driver",
      "present in the driver",
      "frame generation's pacing",
  };
  inline constexpr const char *partName(Part part) { return partNames[size_t(part)]; }

  // "Trace opaque: direct, sun" -> "TraceOpaqueDirectSun".
  std::string shortName(std::string_view pass);
  // A count's value: "1066", "0.17"; of a name that begins with "bytes": "12.3 MB".
  std::string amountText(std::string_view name, double value);

  // Milliseconds and calls by the numbers of PartTable, counts by its count
  // numbers. A number past the end had nothing.
  struct FrameParts {
    std::vector<float> milliseconds, calls, counts;
    uint32_t dropped = 0;
    double at(size_t id) const { return id < milliseconds.size() ? milliseconds[id] : 0; }
    double callsAt(size_t id) const { return id < calls.size() ? calls[id] : 0; }
    double countAt(size_t id) const { return id < counts.size() ? counts[id] : 0; }
    // This much of another frame's part and everything in it, times share.
    void add(const FrameParts &from, double share = 1);
  };

  // The names, numbered as they first come. The first partCount are Part's.
  class PartTable {
  public:
    static constexpr uint32_t none = UINT32_MAX;
    PartTable();
    // A frame's times: every part and the zones below them.
    FrameParts read(const HostFrame &frame);

    size_t size() const { return m_entries.size(); }
    const std::string &name(uint32_t id) const { return m_entries[id].name; }
    uint32_t parent(uint32_t id) const { return m_entries[id].parent; }
    Part top(uint32_t id) const { return m_entries[id].top; }
    const std::vector<uint32_t> &children(uint32_t id) const { return m_entries[id].children; }
    std::string path(uint32_t id) const; // "recording commands > surfaces > materials"
    const std::vector<std::string> &counts() const { return m_countNames; }

    // Without the parts inside it.
    double self(const FrameParts &parts, uint32_t id) const;
    // "surfaces 17.6 (usually 0.9) [materials x3 3.1 (usually 0.2), smaller 0.1, not named 0.3]".
    // Parts inside below `least` ms are added up as smaller; usual may be null.
    std::string text(const FrameParts &parts, const FrameParts *usual, uint32_t id, double least) const;
    // Where the time beyond the usual lies: the part itself, or one inside it
    // that has at least half of it.
    uint32_t deepest(const FrameParts &parts, const FrameParts &usual, uint32_t id) const;

  private:
    struct Entry {
      std::string name;
      uint32_t parent = none;
      Part top{};
      std::vector<uint32_t> children;
    };
    uint32_t child(uint32_t parent, const char *name);
    void read(const ZoneTimes &zones, Part otherwise, FrameParts &out);
    std::vector<Entry> m_entries;
    std::map<std::pair<uint32_t, const char *>, uint32_t> m_known; // by the literal's address
    std::vector<std::string> m_countNames;
    std::map<const char *, uint32_t> m_knownCounts;
  };

  // What every part usually takes: a mean at first, then one that follows
  // slowly and that a stop hardly moves.
  class Usual {
  public:
    void learn(const FrameParts &frame);
    const FrameParts &parts() const { return m_parts; }
    static double follow(double usual, double value, uint64_t learned) {
      return usual + (learned <= 30 ? (value - usual) / double(learned)
                                    : ((value > 1.5 * usual + .2 ? 1.5 * usual + .2 : value) - usual) * .05);
    }

  private:
    FrameParts m_parts;
    uint64_t m_learned = 0;
  };

  // A picture's wall time by part, for the summary of the slow ones.
  struct LaidOut {
    double interval = 0; // ms
    FrameParts parts;    // on the way to this picture, they add up to it
    double unknown = 0;  // with this
    bool waited = false; // for shaders, while the one before it was shown again and again
  };
  // The slow pictures of a stretch against its usual ones (the middle half),
  // the part that lost the most first.
  std::string slowText(const PartTable &table, const std::vector<LaidOut> &pictures);
  // The mean of everything a frame did on both threads.
  std::string partsText(const PartTable &table, const FrameParts &sum, uint64_t frames);

  // The parts of a call of Present and the host's frame after it: take(part,
  // from, to, milliseconds).
  template <class Take> void hostParts(const HostFrame &f, Take &&take) {
    int64_t at = f.entered;
    const auto next = [&](Part part, double ms, double shown = -1) {
      const int64_t from = at;
      at += int64_t(ms * 1e6);
      take(part, from, at, shown < 0 ? ms : shown);
    };
    next(Part::Requests, f.requests);
    next(Part::Mutex, f.mutex);
    next(Part::Wait, f.wait);
    next(Part::Setup, std::max(0.0, f.present - f.wait));
    next(Part::Sleep, f.sleep);
    next(Part::Mods, f.mods);
    next(Part::After, f.after);
    // The game's own time and its calls alternate: one stretch, two amounts.
    const int64_t from = at;
    const double host = std::max(0.0, f.interval - f.total);
    next(Part::Calls, host, std::min(f.api, host));
    at = from;
    next(Part::Game, host, std::max(0.0, host - f.api));
  }
  template <class Take> void renderParts(const RenderedFrame &r, Take &&take) {
    const double known = r.scene + r.fence + r.acquire + r.queueLock + r.record + r.submit + r.queuePresent;
    int64_t at = r.began;
    const auto next = [&](Part part, double ms) {
      const int64_t from = at;
      at += int64_t(ms * 1e6);
      take(part, from, at, ms);
    };
    next(Part::Scene, r.scene);
    next(Part::Fence, r.fence);
    next(Part::Rest, std::max(0.0, double(r.ended - r.began) / 1e6 - known));
    next(Part::Acquire, r.acquire);
    next(Part::QueueLock, r.queueLock);
    next(Part::Record, r.record);
    next(Part::Submit, r.submit);
    next(Part::Present, r.queuePresent);
  }
} // namespace remix::perf
