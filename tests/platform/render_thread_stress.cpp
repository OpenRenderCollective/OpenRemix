// RenderThread started, given frames, waited for and stopped, over and over
// with random delays on both sides: a wake-up that is lost would leave it
// hanging, which the clock on the main thread turns into a failure with the
// watchdog's report. Rounds as the first argument.
#include "platform/render_thread.h"
#include "platform/watchdog.h"
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace remix;
using namespace std::chrono_literals;

namespace {
  void delay(std::minstd_rand &random) {
    switch (random() % 6) {
    case 0:
      std::this_thread::yield();
      break;
    case 1:
      std::this_thread::sleep_for(std::chrono::microseconds(random() % 60));
      break;
    case 2:
    case 3:
      for (volatile uint32_t left = random() % 3000; left; left = left - 1)
        ;
      break;
    default:
      break;
    }
  }
} // namespace

int main(int argc, char **argv) {
  const uint64_t rounds = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20000;
  std::atomic<uint64_t> round{0}, frames{0};
  std::atomic<bool> finished{false}, wrong{false};
  std::thread host([&] {
    std::minstd_rand random(1), inside(2);
    for (; round < rounds; ++round) {
      RenderThread thread;
      uint64_t done = 0; // the job's alone while it runs
      const uint64_t count = 1 + random() % 5;
      for (uint64_t i = 0; i < count; ++i) {
        watch::Presenting present;
        thread.submit([&] {
          delay(inside);
          ++done;
        });
        delay(random);
        if (random() % 3 == 0) {
          thread.wait();
          wrong = wrong || done != i + 1 || !thread.idle();
        }
      }
      if (random() % 2)
        thread.stop();
      if (random() % 4 == 0) { // and once more after a stop
        thread.submit([&] { delay(inside); });
        delay(random);
      }
      thread.stop();
      wrong = wrong || done != count;
      frames += count;
    }
    finished = true;
  });
  uint64_t last = 0;
  auto since = std::chrono::steady_clock::now();
  while (!finished) {
    std::this_thread::sleep_for(20ms);
    if (const uint64_t now = round; now != last) {
      last = now;
      since = std::chrono::steady_clock::now();
    } else if (std::chrono::steady_clock::now() - since > 20s) {
      static watch::Watchdog dog;
      static watch::Text text;
      dog.look(ticks(), text);
      std::fprintf(stderr, "Hangs in round %llu\n%.*s\n", (unsigned long long)last, int(text.view().size()),
                   text.view().data());
      std::_Exit(1);
    }
  }
  host.join();
  if (wrong) {
    std::fprintf(stderr, "A frame was lost or still running after its wait\n");
    return 1;
  }
  std::printf("%llu rounds, %llu frames\n", (unsigned long long)rounds, (unsigned long long)frames.load());
}
