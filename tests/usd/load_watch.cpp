// What a host's loading screen waits for never lasts for ever (usd/load_watch.h).
#include "usd/load_watch.h"

#include <cstdio>
#include <cstdlib>

using namespace std::chrono_literals;
using Watch = remix::usd::LoadWatch;

static void require(bool good, const char *what) {
  if (!good) {
    std::fprintf(stderr, "failed: %s\n", what);
    std::exit(1);
  }
}

int main() {
  const Watch::Clock::time_point start{1h};
  {
    Watch w;
    require(w.step(start, 0, {}) == 0 && w.step(start, 3, {1}) == 3 && w.step(start + 1s, 1, {1}) == 1, "as they are");
    require(w.step(start + 1s + Watch::stalled, 1, {1}) == 0, "told from its last step on");
  }
  {
    // One that does nothing.
    Watch w;
    auto t = start;
    for (; w.step(t, 1, {2, 5}); t += 1s)
      require(t - start < 1h, "a load that stands still is not waited for");
    require(t - start > Watch::stalled && t - start < Watch::stalled + 3s && w.gaveUp(), "after its time");
    require(w.step(t + 1s, 1, {2, 6}) == 0, "nor when it moves again");
    require(w.step(t + 2s, 0, {}) == 0 && !w.gaveUp() && w.step(t + 3s, 1, {1}) == 1, "the next one is");
  }
  {
    // A slow one that goes on; and files written without end.
    Watch w;
    auto t = start;
    uint64_t n = 0;
    for (; w.step(t, 1, {3, ++n}); t += 100s)
      require(t - start < 1h, "nor loads without end");
    require(t - start > Watch::longest, "a slow load has its time");
  }
  std::puts("No loading screen waits for ever");
}
