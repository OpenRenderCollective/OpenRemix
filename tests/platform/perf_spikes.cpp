#include "platform/perf_rows.h"
#include "platform/perf_spikes.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace remix::perf;
namespace {
  void require(bool value, const std::string &message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message.c_str());
      std::exit(1);
    }
  }
  using rows::has;
  constexpr int64_t ms = 1'000'000;
  constexpr uint32_t hostThread = 1, renderThread = 2, otherThread = 3;

  // Frames of 10 ms: the host hands each over after 0.5 ms and goes on with
  // its own work, the render thread records and presents it. A call of Present
  // reports the frame it waited for, one before its own.
  struct Timeline {
    Spikes spikes;
    std::vector<std::string> lines;
    int64_t time = 1000 * ms, picture = 0;
    uint64_t frame = 0;
    RenderedFrame previous, next;
    double game = 9.5, record = 4, present = .3, fence = 2;
    std::vector<Step> steps; // times from the start of the coming frame's rendering

    void run() {
      HostFrame host;
      host.thread = hostThread;
      host.renderThread = true;
      host.entered = time;
      host.waited = previous;
      host.waited.card = {.measured = frame > 2, .idleMeasured = frame > 2, .busy = 9, .idle = 1, .frame = frame - 3};
      host.total = host.present = .5;
      host.interval = std::max(.5 + game, 1 + fence + record + present);
      host.api = 1, host.apiLongest = .1, host.apiLongestName = "remixapi_CreateTexture";
      RenderedFrame r;
      r.frame = ++frame;
      r.thread = renderThread;
      r.began = time + ms / 2;
      r.fence = fence, r.record = record, r.queuePresent = present;
      r.ended = r.began + int64_t((fence + record + present) * ms);
      for (auto step : steps) {
        step.began += r.began;
        step.ended += r.began;
        spikes.addStep(step);
      }
      steps.clear();
      if (picture)
        spikes.addPicture({Picture::Rendered, frame, r.ended}, double(r.ended - picture) / 1e6);
      picture = r.ended;
      time += int64_t(host.interval * ms);
      spikes.addFrame(host);
      previous = r;
      spikes.advance(time, 5, lines);
    }
    void usual(int frames) {
      game = 9.5, record = 4, present = .3, fence = 2;
      for (int i = 0; i < frames; ++i)
        run();
    }
    // The rows of the one slow frame.
    std::string cause() const { return rows::row(lines, "Slow"); }
    std::string row(const char *tag, const std::vector<std::string> &parts) const {
      return rows::row(lines, tag, parts);
    }
    void settle() {
      lines.clear();
      usual(6);
      require(rows::count(lines, "Slow") == 1, "One slow frame, not " + std::to_string(rows::count(lines, "Slow")));
      spikes.restartWindow();
    }
  };
  Step step(Cause cause, uint32_t thread, double from, double to, const char *detail = "") {
    Step s{cause, thread, int64_t(from * ms), int64_t(to * ms), 0, ""};
    std::snprintf(s.detail, sizeof(s.detail), "%s", detail);
    return s;
  }
} // namespace

int main() {
  Timeline t;
  t.usual(100);
  require(t.lines.empty(), "Even frames are not slow");

  // A stop in the driver while a mod is loaded.
  t.present = 412;
  t.steps = {step(Cause::ModLoad, otherThread, -50, 400)};
  t.run();
  t.settle();
  require(has(t.cause(), "cause=\"present in the driver, with a mod being loaded on another thread\"") &&
              has(t.cause(), "evidence=\"a mod being loaded for 96 % of it, at the same time on another thread\"") &&
              has(t.cause(), "usualMs=10.00 cardMs=9.00"),
          "A stop inside present, with the work beside it");
  require(!t.row("SlowPart", {"path=\"present in the driver\" ms=412.00 usualMs=0.3"}).empty(),
          "The part with its usual time");
  double sum = 0;
  for (const auto &line : t.lines)
    if (line.starts_with("[SlowPart]"))
      sum += std::stod(line.substr(line.find(" ms=") + 4));
  const double whole = std::stod(t.cause().substr(t.cause().find(" ms=") + 4));
  require(std::abs(sum - whole) < .05, "The parts add up to the frame");

  // The same, held up by many frees: they are nearer to the driver than the load.
  t.present = 300;
  t.steps = {step(Cause::ModLoad, otherThread, 0, 400)};
  for (int i = 0; i < 10; ++i)
    t.steps.push_back(step(Cause::Free, otherThread + 1, 6 + i * 30, 6 + i * 30 + 25));
  t.run();
  t.settle();
  require(has(t.cause(), "with memory being freed on another thread\"") &&
              !t.row("SlowBeside", {"kind=\"memory being freed\" times=10 ms=250.00"}).empty() &&
              !t.row("SlowBeside", {"kind=\"a mod being loaded\" times=1 ms=400.00"}).empty(),
          "The narrower cause wins, both are listed");

  // Work elsewhere that covers little of it is no cause.
  t.present = 200;
  t.steps = {step(Cause::Allocate, otherThread, 10, 30)};
  t.run();
  t.settle();
  require(has(t.cause(), "cause=\"present in the driver\"") &&
              !t.row("SlowBeside", {"kind=\"memory allocation\" times=1 ms=20.00"}).empty(),
          "Chance is no cause");

  t.record = 90;
  t.steps = {step(Cause::Compile, renderThread, 4, 80, "resolve.comp")};
  t.run();
  t.settle();
  require(has(t.cause(), "cause=\"recording commands: shader compile\"") &&
              !t.row("SlowBeside", {"longest=resolve.comp longestMs=76.00"}).empty() &&
              !t.row("SlowPart", {"path=\"recording commands\" ms=90.00"}).empty(),
          "A compile on the render thread");

  t.game = 150;
  t.steps = {step(Cause::ModLoad, otherThread, 0, 150)};
  t.run();
  t.settle();
  require(has(t.cause(), "cause=\"the host itself\"") && !has(t.cause(), "with a mod"),
          "The host's own stop is its own");
  require(!t.row("SlowMeanwhile", {"thread=render"}).empty(), "What the render thread did meanwhile");

  t.fence = 60;
  t.run();
  t.settle();
  require(has(t.cause(), "cause=\"waiting for the card to finish an earlier frame\""), "The card");

  // A picture without a record of its frame: said to be unknown, not guessed.
  Spikes blind;
  std::vector<std::string> lines;
  for (int i = 0; i < 40; ++i)
    blind.addPicture({Picture::Rendered, uint64_t(i), 1000 * ms}, 10);
  blind.addPicture({Picture::Rendered, 41, 2000 * ms}, 100);
  blind.advance(2100 * ms, 5, lines);
  require(lines.empty(), "Its record may still come");
  blind.advance(4100 * ms, 5, lines);
  require(has(rows::row(lines, "Slow"), "cardMs=n/a cause=unknown") &&
              !rows::row(lines, "SlowPart", {"path=\"not accounted for\" ms=100.00"}).empty(),
          "Unknown is a cause");
  blind.addRepeated();
  blind.addPicture({Picture::Rendered, 42, 5000 * ms}, 900);
  lines.clear();
  blind.advance(9000 * ms, 5, lines);
  require(has(rows::row(lines, "Slow"), "cause=\"shaders being prepared\" lastPictureRepeated=1"),
          "Shaders being prepared");
  // A start of a minute is not the usual time of what follows.
  Spikes start;
  start.addRepeated();
  start.addPicture({Picture::Rendered, 1, 60000 * ms}, 52550);
  for (int i = 0; i < 8; ++i)
    start.addPicture({Picture::Rendered, uint64_t(2 + i), (60020 + 20 * i) * ms}, 20);
  start.addPicture({Picture::Rendered, 10, 60500 * ms}, 275);
  lines.clear();
  start.advance(70000 * ms, 5, lines);
  require(rows::count(lines, "Slow") == 2 && !rows::row(lines, "Slow", {"frame=10", "usualMs=20.00"}).empty() &&
              start.takeLaidOut().at(0).waited,
          "A start is left out of the median");
  // Few rows, but every slow frame is counted, and a longer one always gets its own.
  lines.clear();
  blind.restartWindow();
  for (int i = 0; i < 20; ++i)
    blind.addPicture({Picture::Rendered, uint64_t(50 + i), 10000 * ms}, 100);
  blind.addPicture({Picture::Rendered, 80, 10000 * ms}, 700);
  blind.advance(20000 * ms, 5, lines);
  require(rows::count(lines, "Slow") == 6 && !rows::row(lines, "Slow", {"ms=700.00"}).empty(),
          "The longest is among them");
  std::vector<std::string> causes;
  blind.window().rows(causes, "Cause");
  require(blind.window().slow == 21 && blind.window().logged == 6 &&
              has(causes.at(0), "cause=unknown frames=21 lostMs=2"),
          "All are counted");
}
