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

// Slow frames and their cause ([Slow] in the performance log). A picture that
// took clearly longer than the usual one (isSlow) is held until everything about it has
// arrived, then its wall time is laid out: first what the host's thread did
// until the frame began to render, then the render thread's parts. The part
// that took the most beyond its usual time is the cause. Where that part is a
// call into the driver or a wait for a lock, and work of our own on the same
// or another thread covers at least half of it (a compile, an allocation,
// memory being freed, a mod being loaded), that work is named. Work at the
// same time is evidence, not proof, so the line gives the share it covers.
namespace remix::perf {
  class Spikes {
  public:
    void addPicture(const Picture &picture, double interval); // rendered ones; interval: since the last, ms
    void addRepeated() { ++m_repeated; }
    void addFrame(const HostFrame &frame);
    void addStep(const Step &step);
    void addPasses(const gpu::FrameTimings &timings); // of the frame they name
    void addSample(const ProcessorSample &sample);
    // The rows of the slow frames that can be explained by now. most: how many
    // of a window get rows. atOnce: no longer waits for what may still come.
    void advance(int64_t now, uint64_t most, std::vector<std::string> &lines, bool atOnce = false);

    // Every rendered picture since the last call, slow or not, by part.
    std::vector<LaidOut> takeLaidOut() { return std::exchange(m_laidOut, {}); }
    const PartTable &table() const { return m_table; }
    // The parts of the frame added last, both threads whole.
    const FrameParts &newest() const { return m_frames.back().parts; }

    // Since the last restart: how many, what they took beyond the usual together,
    // how many were explained (the others may be yet), how many got rows, and per
    // cause their count and the time they lost.
    struct Counts {
      uint64_t slow = 0, explained = 0, logged = 0;
      double lost = 0, longestLogged = 0;
      struct Cause {
        uint64_t count = 0;
        double lost = 0;
      };
      std::map<std::string, Cause> causes;
      void rows(std::vector<std::string> &lines, const char *tag) const; // the costliest first
    };
    const Counts &window() const { return m_window; }
    const Counts &all() const { return m_all; }
    void restartWindow() { m_window = {}; }

    double median() const; // of the last 128 pictures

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
    // Its rows; the cause apart.
    std::vector<std::string> explain(const Shown &slow, const std::vector<Piece> &pieces, const LaidOut &laid,
                                     std::string &cause) const;
    void processorRows(const Shown &slow, std::vector<std::string> &lines) const;
    void meanwhileRows(const Shown &slow, const Piece &piece, std::vector<std::string> &lines) const;
    bool passRows(const Shown &slow, std::vector<std::string> &lines) const; // false: it carried no timers
    // The share of a piece that steps of one cause cover, on its own thread or on others.
    double covered(const Piece &piece, Cause cause, bool sameThread) const;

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
