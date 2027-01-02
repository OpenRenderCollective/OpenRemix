#include "platform/event_queue.h"
#include "platform/perf_collector.h"
#include "platform/perf_host.h"
#include "platform/perf_rows.h"
#include <algorithm>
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
  using rows::has;
  constexpr int64_t millisecond = 1'000'000;

  // A host whose every frame costs the same, asynchronous presentation.
  struct Run {
    Collector collector;
    int64_t time = 1000 * millisecond;
    uint64_t frame = 0;
    double interval = 10, game = 2, api = 1, render = 4, fence = 0, busy = 9.8, idle = .2;
    bool card = true, pushPicture = true;
    std::vector<std::string> lines;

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
    void step(const Frame &f, Level level = Level::Summary) {
      if (!frame)
        lines = collector.advance(time, level, 0); // it begins
      collector.take(f);
      time += int64_t(f.host.interval * millisecond);
      if (pushPicture)
        collector.take(Picture{Picture::Rendered, frame, time});
      ++frame;
      for (auto &line : collector.advance(time, level, 0))
        lines.push_back(std::move(line));
    }
    void run(int frames, Level level = Level::Summary) {
      for (int i = 0; i < frames; ++i)
        step(next(), level);
    }
    std::string line(const char *tag, const std::vector<std::string> &parts = {}) const {
      return rows::row(lines, tag, parts);
    }
  };

  std::string limitFor(Run run) {
    Window window;
    window.calls = 1;
    window.host = run.next().host;
    if (run.card) {
      window.busy = {float(run.busy)};
      window.idle = {float(run.idle)};
    }
    const auto times = timesOf(window, nullptr);
    require(near(times.frame, times.host.work + times.host.waits), "The host's thread adds up");
    require(near(times.frame, times.render.work + times.render.waits + times.render.idle), "The render thread adds up");
    require(std::isnan(times.busy) == !run.card, "Without the card's clock, its share is not made up");
    const char *name = limitOf(times.facts);
    return name ? name : "";
  }

  void limits() {
    require(limitFor({}) == "the card", "The card is the limit");
    Run host;
    host.busy = 5, host.idle = 5, host.game = 8;
    require(limitFor(host) == "the host's own work", "The host");
    host.game = 1, host.api = 7;
    require(limitFor(host) == "the host's calls into OpenRemix", "The host's calls");
    Run render;
    render.busy = 5, render.idle = 5, render.render = 9;
    require(limitFor(render) == "OpenRemix's render thread", "The render thread");
    Run blind;
    blind.card = false, blind.fence = 6;
    require(limitFor(blind) == "waiting for the card", "A card without a clock");

    LimitFacts facts{.card = .95, .host = 2, .vsync = true};
    require(has(limitOf(facts), "V-Sync is on"), "With V-Sync a busy card may only be waiting");
    facts = {.card = .3, .host = 15, .hostRan = 2, .calls = 1, .render = 3};
    require(has(limitOf(facts), "waiting by itself"), "A frame limit of the host's own is not work");
    facts.hostRan = 14;
    require(limitOf(facts) == std::string("the host's own work"), "Work is");
    facts.sleep = 20;
    require(limitOf(facts) == std::string("the low latency wait"), "The low latency wait");
    require(!limitOf({}), "Nothing measured, nothing said");
  }

  // The same rule at every frame rate.
  void slowAtAnySpeed() {
    for (const double usual : {33.3, 16.7, 4.2, 2.0}) {
      require(!isSlow(usual, usual) && !isSlow(1.2 * usual, usual), "An even frame is not slow");
      require(isSlow(1.5 * usual + .5, usual), "Half as long again is");
    }
    require(!isSlow(2.9, 2), "A millisecond less than that is not felt");
  }

  void frames() {
    Run run;
    run.run(200);
    auto slow = run.next();
    slow.host.interval = 400;
    run.step(slow);
    run.collector.take(Picture{Picture::Generated, 0, run.time});
    run.collector.take(Picture{Picture::Repeated, 0, run.time});
    auto changed = run.next();
    changed.work.renderWidth = 1706;
    run.step(changed);
    run.run(3000);
    const auto report = run.line("Report"), text = run.line("Frames");
    std::puts((report + "\n" + text).c_str());
    require(has(report, "number=1 level=summary seconds=30.0"), "A report every 30 s");
    require(has(text, " ms=10.1") && has(text, "p50Ms=10.00 p95Ms=10.00 p99Ms=10.00 maxMs=400.00"),
            "The slow frame stays the maximum");
    require(has(text, "slow=2 slowLostMs=390.0 generated=1 shownTwice=0 repeatedWhilePreparing=1"),
            "Time lost in slow frames, of which one came after repeated pictures; other pictures are counted apart");
    require(!run.line("Limit", {"by=\"the card\"", "cardHadWorkPercent=98.0"}).empty(), "The limit");
    require(!run.line("Card", {"time=\"had work\"", "ms=9.80"}).empty() &&
                !run.line("Card", {"time=idle", "ms=0.20"}).empty(),
            "The card's time");
    require(rows::count(run.lines, "Picture") == 4,
            "A change of the picture is said where it happens, and each report has the last one");
    require(!run.line("Picture", {"rendered=1706x720", "shown=2560x1440", "upscaler=\"DLSS + Ray Reconstruction\"",
                                  "quality=quality"})
                 .empty(),
            "The work beside the speed");
    require(!run.line("Memory", {"cardUsedMiB=3558 cardAllowedMiB=12685"}).empty(), "Memory");
    require(run.line("Passes").empty() && run.line("Call").empty(), "No passes at this level");
    size_t times = 0;
    for (const auto &line : run.lines)
      if (line.starts_with("[Times]"))
        times += size_t(std::count(line.begin() + line.find("ms=\""), line.end(), ' ')) + 1;
    const auto rendered = text.substr(text.find("rendered=") + 9);
    // The first picture of a run has none before it.
    require(times == std::stoul(rendered) - 1, "Every frame time is there, whatever the percentiles say");
    const auto last = run.collector.finish(run.time, Level::Summary);
    const auto end = rows::row(last, "End");
    std::puts(end.c_str());
    require(has(end, "maxMs=400.00") && has(end, "slow=2 "), "The end keeps the slowest frame");
    require(!rows::row(last, "EndCause").empty(), "And its cause");
  }

  void unknown() {
    Run blind;
    blind.card = false;
    for (int i = 0; i < 520; ++i) {
      auto f = blind.next();
      f.work.lit = -1;
      f.memory = {};
      blind.step(f, Level::Passes);
    }
    require(!blind.line("Limit", {"cardHadWorkPercent=n/a cardIdleMs=n/a"}).empty() &&
                !blind.line("Card", {"time=\"had work\" frames=0 ms=n/a"}).empty() &&
                !blind.line("Scene", {"bounces=n/a", "litPixelsPercent=n/a"}).empty() &&
                !blind.line("Memory", {"cardUsedMiB=n/a cardAllowedMiB=n/a"}).empty() &&
                !blind.line("Passes", {"timedFrames=0 ms=n/a"}).empty(),
            "What was not measured is n/a, never 0");
  }

  // What changes, and what the host marks, divides the log.
  void changes() {
    Run run;
    Collector &c = run.collector;
    c.take(Note{"[Device] card=\"a card\"", Note::Head});
    c.take(Settings{{{"rtx.a", "1"}, {"rtx.b", "two words"}}});
    run.run(300);
    require(!run.line("Setting", {"name=rtx.a value=1"}).empty() && !has(run.line("Setting"), "was="),
            "What is not at its default, once");
    require(run.line("Report").empty(), "No report yet");
    c.take(Settings{{{"rtx.a", "2"}}});
    run.run(1);
    require(!run.line("Report").empty() && !run.line("Setting", {"name=rtx.a value=2 was=1"}).empty() &&
                !run.line("Setting", {"name=rtx.b value=\"its default\" was=\"two words\""}).empty(),
            "A change ends the report before it");
    size_t report = 0, change = 0;
    for (size_t i = 0; i < run.lines.size(); ++i) {
      if (run.lines[i].starts_with("[Report]"))
        report = i;
      if (has(run.lines[i], "was=1"))
        change = i;
    }
    require(report < change, "And stands after it");
    c.take(Note{"the \"old\" town", Note::Section});
    run.run(10);
    c.take(Note{"a door opens", Note::Mark});
    c.take(Note{"the next part", Note::Section});
    run.run(1);
    require(!run.line("Mark", {"text=\"the \\\"old\\\" town\" section=begins"}).empty() &&
                !run.line("Report", {"number=3", "section=\"the \\\"old\\\" town\""}).empty() &&
                !run.line("Mark", {"text=\"a door opens\""}).empty(),
            "A section is a report of its own");
    const auto head = c.head("2030-01-02", Level::Detail, 2);
    require(has(head.at(0), "[Log] format=1 openremix=") && has(head[0], "date=2030-01-02 level=detail part=2") &&
                !rows::row(head, "Device").empty() && !rows::row(head, "Setting", {"name=rtx.a value=2"}).empty() &&
                !rows::row(head, "Mark", {"the next part"}).empty(),
            "A further file says again what still holds");
    require(c.head("2030-01-02", Level::Detail, 1).size() == 1, "The first has it where it comes");
  }

  void passes() {
    using namespace remix::gpu;
    // 1 tick = 1 us: the tracer 0.1..4.1 with a trace of 2 and one of 1 in it, the UI 4.2..4.5, the end at 5.
    const uint64_t stamps[] = {0, 100, 200, 2200, 2700, 3700, 4100, 4200, 4500, 5000};
    const auto range = [](const char *name, uint32_t begin, uint32_t end, uint32_t parent = noPass) {
      PassRange r;
      std::snprintf(r.name, sizeof(r.name), "%s", name);
      r.begin = begin, r.end = end, r.parent = parent;
      return r;
    };
    const std::vector<PassRange> ranges = {range("Path tracer", 1, 6), range("Trace (wavefront)", 2, 3, 0),
                                           range("Trace (wavefront)", 4, 5, 0), range("Developer UI", 7, 8)};
    Run run;
    for (int i = 0; i < 520; ++i) {
      auto f = run.next();
      const bool timed = passesTimed(uint64_t(i));
      f.host.waited.card.passesTimed = timed;
      f.host.waited.card.busy = timed ? 9.9 : 9.8;
      if (timed)
        run.collector.take(Passes{std::make_unique<FrameTimings>(resolve(ranges, stamps, 0, 9, 64, 1000))});
      run.step(f, Level::Passes);
    }
    const auto whole = run.line("Passes");
    std::puts(whole.c_str());
    require(has(whole, " ms=5.000 ") && has(whole, "inPassesMs=3.300") && has(whole, "timersCostMs=0.100"),
            "The whole first, and what the timers cost");
    double sum = 0;
    std::vector<std::string> names;
    for (const auto &line : run.lines) {
      if (line.starts_with("[Report]") && has(line, "number=2"))
        break;
      if (line.starts_with("[Pass]")) {
        names.push_back(line);
        sum += std::stod(line.substr(line.find(" ms=") + 4));
      }
    }
    require(near(sum, 5), "The passes add up to the frame");
    require(names.size() == 4 && has(names[0], "name=\"Trace (wavefront)\" ms=3.000") &&
                has(names[1], "name=\"Path tracer\" ms=1.000") && has(names[2], "name=\"between the passes\" ms=0.700"),
            "Passes of one name are added, the largest first");
    require(!run.line("Gap", {"after=\"Trace (wavefront)\" before=\"Trace (wavefront)\" ms=0.500"}).empty() &&
                !run.line("Gap", {"before=\"end of the frame\" ms=0.500"}).empty() &&
                !run.line("Gap", {"after=\"start of Path tracer\" before=\"Trace (wavefront)\" ms=0.100"}).empty(),
            "Where the time between passes lies");
    int carried = 0;
    for (uint64_t i = 0; i < 1000; ++i)
      carried += passesTimed(i);
    require(carried > 450 && carried < 550, "About half of the frames are timed");
  }

  void scene() {
    Run run;
    run.run(1);
    static const char draw[] = "drawInstance", create[] = "remixapi_CreateTexture";
    for (int i = 0; i < 510; ++i) {
      auto f = run.next();
      f.work.cacheHits = i % 2 ? .8 : .6;
      f.work.cacheEntries = 5000;
      f.work.instances = 3000 + i % 3;
      for (int j = 0; j < 10; ++j)
        addCall(draw, 2000);
      if (i == 5)
        addCall(create, 900000);
      run.step(f, Level::Passes);
    }
    const auto stats = run.line("Scene");
    std::puts(stats.c_str());
    require(has(stats, "instances=3001 instancesLowest=3000 instancesHighest=3120 lights=1024 activeLights=812 ") &&
                has(stats, "bounces=2 litPixelsPercent=57.0 ") &&
                has(stats, "lightCacheHitPercentLowest=60.0 lightCacheHitPercentHighest=80.0"),
            "What makes two runs comparable");
    require(!run.line("Call", {"name=drawInstance", "longestMs=0.002"}).empty() &&
                !run.line("Call", {"name=CreateTexture", "longestMs=0.900"}).empty(),
            "The host's calls by name");
  }

  void memory() {
    Run run;
    recording = true; // the steps below are counted only while a log runs
    const auto with = [&](uint64_t mebibytes, int count) {
      for (int i = 0; i < count; ++i) {
        auto f = run.next();
        f.memory.used = mebibytes << 20;
        run.step(f);
      }
    };
    with(3000, 100);
    with(3100, 700);
    require(run.line("MemoryGrowth").empty(), "Little growth is not worth a row");
    with(2900, 10); // less than before: counted from here
    with(3050, 700);
    const auto line = run.line("MemoryGrowth");
    std::puts(line.c_str());
    require(has(line, "cardUsedMiB=3050 cardAllowedMiB=12685 grewMiB=150 "), "Growth");
    {
      const Timed step(Cause::Allocate, 300u << 20, "host passes");
    }
    run.lines.clear();
    with(3400, 700);
    require(has(run.line("MemoryGrowth"), "ourAllocations=1 ourAllocationsMiB=300"), "What was allocated is counted");
    recording = false;
    const auto before = StepSums::current();
    {
      const Timed step(Cause::Allocate, 300u << 20, "host passes");
    }
    require(StepSums::current().causes[size_t(Cause::Allocate)].count == before.causes[size_t(Cause::Allocate)].count,
            "Nothing is counted while it is off");
  }

  void stopped() {
    Collector collector;
    std::vector<std::string> lines;
    for (int64_t second = 0; second < 200; ++second)
      for (auto &line : collector.advance(second * 1000 * millisecond + 1, Level::Summary, 0))
        lines.push_back(std::move(line));
    require(lines.size() == 1 && has(lines[0], "[NoPicture] seconds=30"), "Silence is said once");
  }

  // The host's parts on a thread that makes no frames.
  void hostElsewhere() {
    const char *name = host::kept("streaming");
    require(name == host::kept(std::string("streaming").c_str()) && host::isKept(name) && !host::isKept("streaming"),
            "One pointer for one name");
    static std::vector<Step> steps;
    stepSink = [](const Step &step) { steps.push_back(step); };
    host::begin("while it is off");
    host::end();
    recording = true;
    host::begin("streaming");
    host::begin("unpacking");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    host::end();
    host::end();
    host::end(); // one too many
    host::count("files", 3);
    std::thread([] { host::count("files", 4); }).join();
    require(steps.size() == 1 && steps[0].cause == Cause::Host && steps[0].detail == std::string("streaming"),
            "The outermost part is the work beside the frames");
    recordZones();
    host::takeCounts();
    const auto times = takeZones();
    require(times->counts.size() == 1 && times->counts[0].value == 7, "Counts of all threads go to the next frame");
    host::takeCounts();
    require(takeZones()->counts.empty(), "Once");
    std::vector<std::string> many;
    for (int i = 0; i < 2000; ++i)
      many.push_back("name " + std::to_string(i));
    size_t own = 0;
    for (const auto &text : many)
      own += text == host::kept(text.c_str());
    require(own > 700 && own < 800 && host::isKept(host::kept("one more")), "Names without an end stay bounded");
    const std::string longName(100, 'x');
    require(std::string(host::kept(longName.c_str())).size() <= 63 && host::kept(nullptr), "Any text is taken");
    recordZones(false);
    recording = false;
    stepSink = nullptr;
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
    std::filesystem::remove_all(directory);
    const auto path = directory / "performance.log";
    Log &l = log();
    require(!l.running() && l.level() == Level::Off && !std::filesystem::exists(path), "Off until it is asked for");
    l.push(Note{"[Row] of=nobody"});
    require(l.start(path, Level::Passes) && l.running() && l.passes(), "The log starts");
    l.push(Note{"[Row] of=first"});
    l.flush();
    // As a program that ends here would leave it.
    auto text = contents(path);
    require(text.starts_with("# ") && has(text, "] [Log] format=1 ") && has(text, "] [Row] of=first\n") &&
                has(text, "] [Now] ") && !has(text, "nobody"),
            "Flushed text is in the file while the program runs");
    l.push(Note{"[Row] of=second"});
    l.stop();
    l.push(Note{"[Row] of=nobody"});
    text = contents(path);
    require(has(text, "of=second\n") && has(text, "[End] ") && !has(text, "[Now]") && !has(text, "nobody"),
            "The end takes the place of the running row");
    require(std::count(text.begin(), text.end(), '\n') == 5, "One line each");

    // Switched on again in the same program: the same file goes on.
    require(l.start(path) && !l.passes(), "The log starts again");
    l.push(Note{"[Row] of=third"});
    l.setLevel(Level::Detail);
    require(l.level() == Level::Detail, "The level changes while it runs");
    l.stop();
    text = contents(path);
    require(has(text, "of=first") && has(text, "of=third") &&
                !std::filesystem::exists(directory / "performance.previous.log"),
            "Nothing of what was recorded before is lost");

    // No larger than its limit: the full one is put aside, and the next begins with the same head.
    require(l.start(path), "And again");
    l.push(Note{"[Device] card=one", Note::Head});
    const std::string filler(1 << 20, 'x');
    for (int i = 0; i < 20; ++i)
      l.push(Note{"[Row] text=" + filler});
    l.flush();
    l.push(Note{"[Row] of=later"});
    l.stop();
    text = contents(path);
    require(std::filesystem::file_size(directory / "performance.earlier.log") >= Log::fileLimit &&
                text.size() < 1 << 20 && has(text, "part=2") && has(text, "[Device] card=one") && has(text, "of=later"),
            "A file limit");

    // Another program finds the file of this one.
    const auto other = directory / "other" / "performance.log";
    std::filesystem::create_directories(other.parent_path());
    std::ofstream(other) << "of the run before\n";
    require(l.start(other), "Another file");
    l.stop();
    require(has(contents(other.parent_path() / "performance.previous.log"), "of the run before") &&
                !has(contents(other), "of the run before"),
            "The run before is kept");
    require(!l.start(path / "inside a file.log") && !l.running(), "A file that cannot be made leaves it off");
  }
} // namespace

int main(int argc, char **argv) {
  limits();
  slowAtAnySpeed();
  frames();
  unknown();
  changes();
  passes();
  scene();
  memory();
  stopped();
  hostElsewhere();
  queue();
  file(argc > 1 ? argv[1] : "performance-log-test");
}
