#include "platform/event_queue.h"
#include "platform/perf_collector.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

using namespace remix::perf;
namespace {
  void require(bool value, const std::string &message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message.c_str());
      std::exit(1);
    }
  }
  bool near(double a, double b, double by = 1e-3) { return std::abs(a - b) <= by; }
  bool has(const std::string &text, const char *part) { return text.find(part) != text.npos; }
  constexpr int64_t millisecond = 1'000'000;

  // A game whose every frame costs the same, asynchronous presentation.
  struct Run {
    Collector collector;
    int64_t time = 1000 * millisecond;
    uint64_t frame = 0;
    double interval = 10, game = 2, api = 1, render = 4, fence = 0, busy = 9.8, idle = .2;
    bool card = true, pushPicture = true;
    std::vector<Line> lines;

    Frame next() {
      Frame f;
      auto &h = f.host;
      h.entered = time;
      h.interval = interval;
      h.renderThread = true;
      h.total = interval - game - api;
      h.wait = h.total - .5;
      h.present = h.total;
      h.api = api;
      auto &r = h.waited;
      r.frame = frame;
      r.render = render + fence;
      r.fence = fence;
      r.record = render;
      r.ended = time + int64_t(interval * millisecond);
      r.began = r.ended - int64_t(r.render * millisecond);
      r.card = {.measured = card, .idleMeasured = card, .busy = busy, .idle = idle};
      f.work = {.renderer = "ray traced",
                .upscaler = "DLSS + Ray Reconstruction",
                .mode = "quality",
                .renderWidth = 1280,
                .renderHeight = 720,
                .outputWidth = 2560,
                .outputHeight = 1440,
                .lit = .57,
                .bounces = 2,
                .lights = 1024,
                .activeLights = 812,
                .instances = 3120};
      f.memory = {3558ull << 20, 12685ull << 20};
      return f;
    }
    void step(const Frame &f, bool detailed = false) {
      collector.take(f);
      time += int64_t(f.host.interval * millisecond);
      if (pushPicture)
        collector.take(Picture{Picture::Rendered, frame, time});
      ++frame;
      for (auto &line : collector.advance(time, detailed, 0))
        lines.push_back(std::move(line));
    }
    void run(int frames, bool detailed = false) {
      for (int i = 0; i < frames; ++i)
        step(next(), detailed);
    }
    std::string line(const char *tag) const {
      for (const auto &l : lines)
        if (l.text.starts_with(tag))
          return l.text;
      return {};
    }
  };

  Limit limitFor(Run run) {
    Window window;
    window.calls = 1;
    window.host = run.next().host;
    if (run.card) {
      window.busy = {float(run.busy)};
      window.idle = {float(run.idle)};
    }
    return limitOf(window);
  }

  void limits() {
    auto limit = limitFor({});
    require(limit.name == "GPU-bound" && near(limit.busy, .98) && near(limit.processor, 4), "The card is the limit");
    Run game;
    game.busy = 5, game.idle = 5, game.game = 8;
    limit = limitFor(game);
    require(limit.name == "CPU-bound (the game)" && near(limit.idle, 5) && near(limit.processor, 9.5), "The game");
    Run render;
    render.busy = 5, render.idle = 5, render.render = 9;
    require(limitFor(render).name == "CPU-bound (OpenRemix's render thread)", "The render thread");
    Run blind;
    blind.card = false, blind.fence = 6;
    limit = limitFor(blind);
    require(limit.busy < 0 && limit.name == "waiting for the card",
            "Without the card's clock, its share is not made up");
  }

  void frames() {
    Run run;
    run.run(200);
    // Two slow frames, a stretch of generated pictures, a change of the work.
    auto slow = run.next();
    slow.host.interval = 400;
    run.step(slow);
    run.collector.take(Picture{Picture::Generated, 0, run.time});
    run.collector.take(Picture{Picture::Repeated, 0, run.time});
    auto changed = run.next();
    changed.work.renderWidth = 1706;
    run.step(changed);
    run.run(3000);
    const auto text = run.line("[Perf] ");
    std::puts(text.c_str());
    require(has(text, "GPU-bound") && has(text, " ray traced frames, "), "The names scripts look for");
    require(has(text, "p50/p95/p99 10.0/10.0/10.0, max 400.0"), "The slow frame stays the maximum");
    require(has(text, "1 slow frames (over 1.5 x p50) lost 390 ms"), "Time lost in slow frames");
    require(has(text, "generated 1, shown twice 0, repeated while preparing 1"), "Other pictures are counted apart");
    require(has(text, "1280x720 -> 2560x1440 DLSS + Ray Reconstruction quality, 57.0% of the pixels lit, 2 bounces"),
            "The work beside the speed");
    require(has(text, "CHANGED 2 times"), "A change of the work is said");
    require(has(text, "card memory 3558 of 12685 MiB"), "Memory");
    const auto summary = run.collector.summary(run.time);
    std::puts(summary.c_str());
    require(has(summary, "max 400.0") && has(summary, "1 slow frames"), "The summary keeps the slowest frame");
    require(run.line("[PerfFrame]").empty(), "No detailed lines at the players' level");
  }

  void detailed() {
    Run run;
    run.run(320, true);
    const auto text = run.line("[PerfFrame]");
    std::puts(text.c_str());
    require(has(text, "[PerfFrame] frames=300 ids=0-") &&
                has(text, "| frameMs p50=10.00 p95=10.00 p99=10.00 max=10.00 ") &&
                has(text, "| gpuBusyEstMs p50=9.80 ") && has(text, "gpuIdle=2.00% ") && has(text, "verdict=GPU-bound"),
            "[PerfFrame] as Remix Plus writes it");
    Run blind;
    blind.card = false;
    blind.next();
    for (int i = 0; i < 320; ++i) {
      auto f = blind.next();
      f.work.lit = -1;
      f.memory = {};
      blind.step(f, true);
    }
    const auto unknown = blind.line("[PerfFrame]");
    require(has(unknown, "gpuBusyEstMs n/a | gpuIdle=n/a") && has(unknown, "pixels lit n/a"),
            "What was not measured is n/a, never 0");
  }

  void passes() {
    using namespace remix::gpu;
    require(shortName("Trace opaque: direct, sun") == "TraceOpaqueDirectSun", "Short names");
    // 1 tick = 1 us: the tracer 0.1..4.1 with a trace of 2 and one of 1 in it, the UI 4.2..4.5, the end at 5.
    const uint64_t stamps[] = {0, 100, 200, 2200, 2700, 3700, 4100, 4200, 4500, 5000};
    const auto range = [](const char *name, uint32_t begin, uint32_t end, uint32_t parent = noPass) {
      PassRange r;
      std::snprintf(r.name, sizeof(r.name), "%s", name);
      r.begin = begin, r.end = end, r.parent = parent;
      return r;
    };
    const std::vector<PassRange> ranges = {range("Path tracer: barriers, copies, other", 1, 6),
                                           range("Trace (wavefront)", 2, 3, 0), range("Trace (wavefront)", 4, 5, 0),
                                           range("Developer UI", 7, 8)};
    Run run;
    for (int i = 0; i < 320; ++i) {
      auto f = run.next();
      const bool timed = passesTimed(uint64_t(i));
      f.host.waited.card.passesTimed = timed;
      f.host.waited.card.busy = timed ? 9.9 : 9.8;
      if (timed)
        run.collector.take(Passes{std::make_unique<FrameTimings>(resolve(ranges, stamps, 0, 9, 64, 1000))});
      run.step(f, true);
    }
    const auto text = run.line("[PerfGpu]"), gaps = run.line("[PerfGpuGaps]");
    std::puts(text.c_str());
    std::puts(gaps.c_str());
    require(has(text,
                "(stage=p50/p95/max ms, sorted by avg) TraceWavefront=3.000/3.000/3.000 "
                "PathTracerBetweenPasses=1.000/1.000/1.000 NoPass=0.700/0.700/0.700 DeveloperUI=0.300/0.300/0.300 |"),
            "Passes of one name are added, the time between them is a row of its own");
    require(has(text, "passes together p50 3.300, whole frame p50 5.000"), "The rows add up to the frame");
    require(has(text, "cost: +0.100 ms a frame"), "What the timers cost");
    require(has(gaps, "TraceWavefront>TraceWavefront=0.500/") && has(gaps, "TraceWavefront>PathTracerEnd=0.400/") &&
                has(gaps, "PathTracerStart>TraceWavefront=0.100/") && has(gaps, "DeveloperUI>FrameEnd=0.500/"),
            "Where the time between passes lies");
    Run none;
    none.run(320, true);
    require(has(none.line("[PerfGpu]"), "[PerfGpu] n/a"), "No timers, no numbers");
    int carried = 0;
    for (uint64_t i = 0; i < 1000; ++i)
      carried += passesTimed(i);
    require(carried > 450 && carried < 550, "About half of the frames are timed");
  }

  void scene() {
    Run run;
    run.run(1);
    static const char draw[] = "drawInstance", create[] = "remixapi_CreateTexture";
    for (int i = 0; i < 310; ++i) {
      auto f = run.next();
      f.work.cacheHits = i % 2 ? .8 : .6;
      f.work.cacheEntries = 5000;
      f.work.instances = 3000 + i % 3;
      for (int j = 0; j < 10; ++j)
        addCall(draw, 2000);
      if (i == 5)
        addCall(create, 900000);
      run.step(f, true);
    }
    const auto stats = run.line("[SceneStats]"), calls = run.line("[PerfApi]");
    std::puts(stats.c_str());
    std::puts(calls.c_str());
    require(has(stats, "tlasInstances=300") && has(stats, "(3000 to 3002)") && has(stats, "lights=1024 active=812 ") &&
                has(stats, "bounces=2 sparseRate=0.570 ") && has(stats, "(60.00 to 80.00)") &&
                has(stats, "render=1280x720 output=2560x1440 upscaler=\"DLSS + Ray Reconstruction quality\"") &&
                has(stats, "vramMiB driverUsed=3558 budget=12685"),
            "What makes two runs comparable");
    require(has(calls, "(name=calls/frame,us/frame,maxUs) DrawInstance=") && has(calls, ",2.00 CreateTexture=0.00,") &&
                has(calls, ",900.00 |"),
            "The host's calls by name, the costliest first");
    Run raster;
    for (int i = 0; i < 310; ++i) {
      auto f = raster.next();
      f.work.lit = -1;
      raster.step(f, true);
    }
    require(has(raster.line("[SceneStats]"), "bounces=n/a sparseRate=n/a cacheHit=n/a cacheEntries=n/a"),
            "What was not measured is not 0");
  }

  void memory() {
    Run run;
    const auto with = [&](uint64_t mebibytes, int count) {
      for (int i = 0; i < count; ++i) {
        auto f = run.next();
        f.memory.used = mebibytes << 20;
        run.step(f);
      }
    };
    with(3000, 100);
    with(3100, 700);
    require(run.line("[VramGrowth]").empty(), "Little growth is not worth a line");
    with(2900, 10); // less than before: counted from here
    with(3050, 700);
    const auto line = run.line("[VramGrowth]");
    std::puts(line.c_str());
    require(has(line, "driver usage 3050 MiB / budget 12685 MiB | +150 MiB in "), "Growth");
    {
      const remix::perf::Timed step(remix::perf::Cause::Allocate, 300u << 20, "host passes");
    }
    run.lines.clear();
    with(3400, 700);
    require(
        has(run.line("[VramGrowth]"), " 1 allocations for meshes, textures, host passes and the path tracer, 300 MiB "),
        "What was allocated is counted");
  }

  void stopped() {
    Collector collector;
    std::vector<Line> lines;
    for (int64_t second = 0; second < 200; ++second)
      for (auto &line : collector.advance(second * 1000 * millisecond + 1, false, 0))
        lines.push_back(std::move(line));
    require(lines.size() == 1 && has(lines[0].text, "no picture for 30 s"), "Silence is said once");
  }

  void queue() {
    remix::EventQueue<int, 1024> queue;
    std::vector<std::thread> threads;
    std::atomic<int> pushed{0};
    for (int t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        for (int i = 0; i < 20000; ++i)
          if (queue.push(1))
            ++pushed;
      });
    int popped = 0, value = 0;
    for (int i = 0; i < 200000; ++i)
      popped += queue.pop(value);
    for (auto &thread : threads)
      thread.join();
    while (queue.pop(value))
      ++popped;
    require(popped == pushed.load() && popped > 0, "Every event that found room comes out once");
    int full = 0;
    while (queue.push(2))
      ++full;
    require(full == 1024 && queue.pop(value) && value == 2 && queue.push(3), "A full queue refuses, without waiting");
  }

  std::string contents(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
  }
  void file(const std::filesystem::path &directory) {
    const auto path = directory / "performance.log";
    Log &l = log();
    require(l.start(path), "The log starts");
    l.push(Note{"[Start] first run"});
    l.flush();
    // As a program that ends here would leave it.
    auto text = contents(path);
    require(text.starts_with("[") && has(text, "info:  [Start] first run\n") && has(text, "[PerfNow]"),
            "Flushed text is in the file while the program runs");
    l.push(Note{"[Start] second line"});
    l.stop();
    l.push(Note{"after the end"});
    text = contents(path);
    require(has(text, "second line\n") && has(text, "[PerfSummary]") && !has(text, "[PerfNow]") &&
                !has(text, "after the end"),
            "The summary takes the place of the running line");
    require(std::count(text.begin(), text.end(), '\n') == 3, "One line each");
    require(l.start(path), "The log starts again");
    l.stop();
    require(has(contents(directory / "performance.previous.log"), "first run"), "The run before is kept");
    require(!l.start(directory / "performance.log" / "inside a file.log"), "A file that cannot be made");
  }
} // namespace

int main(int argc, char **argv) {
  limits();
  frames();
  detailed();
  passes();
  scene();
  memory();
  stopped();
  queue();
  file(argc > 1 ? argv[1] : "performance-log-test");
}
