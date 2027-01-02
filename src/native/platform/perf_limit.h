#pragma once

// What holds the frame rate back, from figures that somebody has measured.
// Nothing else of the performance log is needed for it, so that whatever shows
// the limit (the log, an overlay) says the same.
namespace remix::perf {
  // Milliseconds a frame, wall time. Below 0: not measured.
  struct LimitFacts {
    double card = -1;              // share of the time the card had work, 0 to 1
    double host = 0, hostRan = -1; // the host's own work on the thread that calls Present, and its processor time
    double calls = 0;              // its calls into OpenRemix
    double render = 0;             // the render thread's work, without its waits
    double screen = 0;             // waiting for an image, and in present
    double sleep = 0;              // the low latency wait
    double cardWait = 0;           // waiting for the card to finish a frame
    bool vsync = false;
  };
  inline constexpr double cardIsLimit = .9;

  // Null: nothing is known.
  inline const char *limitOf(const LimitFacts &f) {
    if (f.card >= cardIsLimit)
      return f.vsync ? "the card, or the screen it waits for (V-Sync is on)" : "the card";
    // The card has time to spare, or cannot be read: the longest of what the
    // frame goes through on the processor's side.
    const char *name = nullptr;
    double most = 0;
    const auto consider = [&](double milliseconds, const char *what) {
      if (milliseconds > most)
        most = milliseconds, name = what;
    };
    // A thread that hardly ran did not work: it waits by itself, for a limit of
    // its own, another thread or the disk.
    const bool waits = f.hostRan >= 0 && f.hostRan < .5 * (f.host + f.calls) && f.host >= f.calls;
    consider(f.host + f.calls, waits ? "the host, waiting by itself (a frame limit, or another thread of its)"
                               : f.host >= f.calls ? "the host's own work"
                                                   : "the host's calls into OpenRemix");
    consider(f.render, "OpenRemix's render thread");
    consider(f.screen, "presenting (the screen or the driver)");
    consider(f.sleep, "the low latency wait");
    if (f.card < 0)
      consider(f.cardWait, "waiting for the card");
    return name;
  }
} // namespace remix::perf
