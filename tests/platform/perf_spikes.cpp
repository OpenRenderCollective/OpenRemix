#include "platform/perf_spikes.h"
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
  bool has(const std::string &text, const char *part) { return text.find(part) != text.npos; }
  constexpr int64_t ms = 1'000'000;
  constexpr uint32_t hostThread = 1, renderThread = 2, otherThread = 3;

  // Frames of 10 ms: the host hands each over after 0.5 ms and goes on with
  // the game, the render thread records and presents it. A call of Present
  // reports the frame it waited for, one before its own.
  struct Timeline {
    Spikes spikes;
    std::vector<Line> lines;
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
      spikes.advance(time, false, lines);
    }
    void usual(int frames) {
      game = 9.5, record = 4, present = .3, fence = 2;
      for (int i = 0; i < frames; ++i)
        run();
    }
    std::string line() {
      usual(6);
      require(lines.size() == 1, "One line for one slow frame, not " + std::to_string(lines.size()));
      std::puts(lines[0].text.c_str());
      require(lines[0].warning, "A slow frame is a warning");
      auto text = lines[0].text;
      lines.clear();
      spikes.restartWindow();
      return text;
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

  // The stop seen while a mod was reloaded.
  t.present = 412;
  t.steps = {step(Cause::ModLoad, otherThread, -50, 400)};
  t.run();
  auto text = t.line();
  require(has(text, "cause=\"present in the driver, with a mod being loaded on another thread\"") &&
              has(text, "(a mod being loaded for 96% of it") &&
              has(text, "present in the driver 412.0 (usually 0.3)") && has(text, "median=10.00") &&
              has(text, "gpuBusyEst=9.00"),
          "A stop inside present, with the work beside it");

  // The same, held up by many frees: they are nearer to the driver than the load.
  t.present = 300;
  t.steps = {step(Cause::ModLoad, otherThread, 0, 400)};
  for (int i = 0; i < 10; ++i)
    t.steps.push_back(step(Cause::Free, otherThread + 1, 6 + i * 30, 6 + i * 30 + 25));
  t.run();
  text = t.line();
  require(has(text, "with memory being freed on another thread\"") && has(text, "memory being freed x10 250.0 ms") &&
              has(text, "a mod being loaded x1 400.0 ms"),
          "The narrower cause wins, both are listed");

  // Work elsewhere that covers little of it is no cause.
  t.present = 200;
  t.steps = {step(Cause::Allocate, otherThread, 10, 30)};
  t.run();
  text = t.line();
  require(has(text, "cause=\"present in the driver\"") && has(text, "memory allocation x1 20.0 ms"),
          "Chance is no cause");

  t.record = 90;
  t.steps = {step(Cause::Compile, renderThread, 4, 80, "resolve.comp")};
  t.run();
  text = t.line();
  require(has(text, "cause=\"recording commands: shader compile\"") && has(text, "longest: resolve.comp 76.0") &&
              has(text, "recording commands 90.0 (usually "),
          "A compile on the render thread");

  t.game = 150;
  t.steps = {step(Cause::ModLoad, otherThread, 0, 150)};
  t.run();
  text = t.line();
  require(has(text, "cause=\"the game itself\"") && !has(text, "with a mod"), "The game's own stop is the game's");

  t.fence = 60;
  t.run();
  text = t.line();
  require(has(text, "cause=\"waiting for the card to finish an earlier frame\""), "The card");

  // A picture without a record of its frame: said to be unknown, not guessed.
  Spikes blind;
  std::vector<Line> lines;
  for (int i = 0; i < 40; ++i)
    blind.addPicture({Picture::Rendered, uint64_t(i), 1000 * ms}, 10);
  blind.addPicture({Picture::Rendered, 41, 2000 * ms}, 100);
  blind.advance(2100 * ms, false, lines);
  require(lines.empty(), "Its record may still come");
  blind.advance(4100 * ms, false, lines);
  require(lines.size() == 1 && has(lines[0].text, "cause=\"unknown\"") && has(lines[0].text, "gpuBusyEst=n/a") &&
              has(lines[0].text, "not accounted for 100.0"),
          "Unknown is a cause");
  blind.addRepeated();
  blind.addPicture({Picture::Rendered, 42, 5000 * ms}, 900);
  lines.clear();
  blind.advance(9000 * ms, false, lines);
  require(has(lines.at(0).text, "cause=\"shaders being prepared\"") && has(lines[0].text, "repeated 1 times"),
          "Shaders being prepared");
  // A start of a minute is not the usual time of what follows.
  Spikes start;
  start.addRepeated();
  start.addPicture({Picture::Rendered, 1, 60000 * ms}, 52550);
  start.addPicture({Picture::Rendered, 2, 60275 * ms}, 275);
  lines.clear();
  start.advance(70000 * ms, false, lines);
  require(lines.size() == 2 && has(lines[1].text, "median=0.00") && start.takeLaidOut().at(0).waited,
          "A start is left out of the median");
  // Few lines, but every slow frame is counted, and a longer one always gets its line.
  lines.clear();
  blind.restartWindow();
  for (int i = 0; i < 20; ++i)
    blind.addPicture({Picture::Rendered, uint64_t(50 + i), 10000 * ms}, 100);
  blind.addPicture({Picture::Rendered, 80, 10000 * ms}, 700);
  blind.advance(20000 * ms, false, lines);
  require(lines.size() == 6 && has(lines[5].text, "ms=700.00"), "The longest is among the lines");
  require(blind.window().spikes == 21 && blind.window().logged == 6 && has(blind.window().text(), "21 x unknown"),
          "All are counted");
}
