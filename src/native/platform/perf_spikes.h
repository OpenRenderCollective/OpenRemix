#pragma once
#include "platform/perf_log.h"
#include "platform/perf_parts.h"
#include "platform/perf_threads.h"
#include <array>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

// Slow frames and their cause ([Spike] in the performance log). A picture that
// took much longer than the usual one is held until everything about it has
// arrived, then its wall time is laid out: first what the host's thread did
// until the frame began to render, then the render thread's parts. The part
// that took the most beyond its usual time is the cause. Where that part is a
// call into the driver or a wait for a lock, and work of our own on the same
// or another thread covers at least half of it (a compile, an allocation,
// memory being freed, a mod being loaded), that work is named. Work at the
// same time is evidence, not proof, so the line gives the share it covers.
namespace remix::perf {
  struct Line {
    std::string text;
    bool warning = false;
  };

  class Spikes {
  public:
    void addPicture(const Picture &picture, double interval); // rendered ones; interval: since the last, ms
    void addRepeated() { ++m_repeated; }
    void addFrame(const HostFrame &frame);
    void addStep(const Step &step);
    void addPasses(const gpu::FrameTimings &timings); // of the frame they name
    void addSample(const ProcessorSample &sample);
    // The lines of the slow frames that can be explained by now.
    void advance(int64_t now, bool detailed, std::vector<Line> &lines);

    // Every rendered picture since the last call, slow or not, by part.
    std::vector<LaidOut> takeLaidOut() { return std::exchange(m_laidOut, {}); }
    const PartTable &table() const { return m_table; }
    // The parts of the frame added last, both threads whole.
    const FrameParts &newest() const { return m_frames.back().parts; }

    // Since the last restart: how many, how many got a line, and per cause
    // their count and the time they lost.
    struct Counts {
      uint64_t spikes = 0, logged = 0;
      double longestLogged = 0;
      struct Cause {
        uint64_t count = 0;
        double lost = 0;
      };
      std::map<std::string, Cause> causes;
      void add(const std::string &cause, double lost);
      std::string text() const;
    };
    const Counts &window() const { return m_window; }
    const Counts &all() const { return m_all; }
    void restartWindow() { m_window = {}; }

    static constexpr uint64_t linesPerWindow = 5, linesPerWindowDetailed = 60;

  private:
    struct Recorded {
      HostFrame host;
      FrameParts parts;
    };
    struct Shown { // a rendered picture
      uint64_t frame = 0;
      int64_t from = 0, to = 0;
      double interval = 0, median = 0;
      bool slow = false;
      uint32_t repeated = 0; // pictures repeated within it, while shaders were prepared
    };
    struct Piece {
      Part part{};
      int64_t from = 0, to = 0;
      uint32_t thread = 0;
      const Recorded *frame = nullptr; // whose part it is; null: the presenter's
      double share = 1;                // of that frame's part
      double milliseconds = 0;         // may be less than its place in time (Calls and Game share theirs)
    };
    std::vector<Piece> layOut(const Shown &picture) const;
    LaidOut add(const Shown &picture, const std::vector<Piece> &pieces) const;
    std::string explain(const Shown &slow, const std::vector<Piece> &pieces, const LaidOut &laid,
                        std::string &cause) const;
    std::string processorText(const Shown &slow) const;
    std::string meanwhileText(const Piece &piece) const; // the render thread beside it
    std::string passesText(const Shown &slow) const;
    // The share of a piece that steps of one cause cover, on its own thread or on others.
    double covered(const Piece &piece, Cause cause, bool sameThread) const;
    double median() const;

    std::deque<Recorded> m_frames;
    std::deque<Step> m_steps;
    std::deque<Shown> m_pending;
    std::deque<ProcessorSample> m_samples;
    PartTable m_table;
    Usual m_usual;
    std::vector<LaidOut> m_laidOut;
    // The card's passes: of the newest timed frames, and what they usually take.
    struct TimedPasses {
      uint64_t frame = 0;
      std::vector<float> milliseconds; // by m_passes' number
    };
    std::deque<TimedPasses> m_timed;
    std::map<std::string, size_t, std::less<>> m_passes;
    std::vector<double> m_usualPasses;
    uint64_t m_learnedPasses = 0;
    std::array<float, 128> m_recent{};
    size_t m_recentCount = 0;
    uint32_t m_repeated = 0;
    uint64_t m_renderedFrame = 0, m_cardFrame = 0; // the newest there is a record of
    Counts m_window, m_all;
  };
} // namespace remix::perf
