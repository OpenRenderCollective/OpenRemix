#include "platform/perf_stats.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool near(double a, double b) { return std::abs(a - b) < 1e-4; }
} // namespace

int main() {
  using namespace remix::perf;
  require(distribution({}).count == 0, "Nothing measured counts nothing");
  // 98 frames of 10 ms, one of 40 and one of 400: both stay in every figure.
  std::vector<float> values(98, 10.f);
  values.insert(values.begin(), 400.f);
  values.insert(values.begin() + 50, 40.f);
  const auto d = distribution(values);
  require(d.count == 100 && near(d.p50, 10) && near(d.p95, 10), "Percentiles");
  require(near(d.p99, 400) && near(d.maximum, 400), "The slowest frame is the 99th percentile and the maximum");
  require(near(d.average, 14.2), "Average over all");
  require(near(d.slowest1, 400) && near(d.slowest5, (400 + 40 + 3 * 10) / 5.), "The slowest 1 % and 5 %");

  // The card's clock, 1 tick = 1 ms: 10 at work, 5 idle, 20 at work.
  CardClock clock;
  auto frame = clock.add(100, 110, 64, 1e6);
  require(frame.measured && !frame.idleMeasured && near(frame.busy, 10), "The first frame has no idle time");
  frame = clock.add(115, 135, 64, 1e6);
  require(frame.idleMeasured && near(frame.idle, 5) && near(frame.busy, 20), "Idle between frames");
  // Begun while the frame before still ran: that part is not counted twice.
  frame = clock.add(130, 150, 64, 1e6);
  require(near(frame.idle, 0) && near(frame.busy, 15), "Overlapping frames");
  // A 32-bit counter that wraps between two frames, and within one.
  clock.reset();
  clock.add(0xfffffff0ull, 0xfffffffaull, 32, 1e6);
  frame = clock.add(0xfffffffeull, 0x6ull, 32, 1e6);
  require(near(frame.idle, 4) && near(frame.busy, 8), "Counter wrap");
  require(!clock.add(1, 2, 0, 1).measured, "A queue without timestamps measures nothing");
}
