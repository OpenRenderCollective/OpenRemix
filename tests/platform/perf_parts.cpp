// The parts of a frame by name: zones as they nest and close, sums that add
// up with "not named", usual values, and the summary of slow pictures. With
// "cost" as the argument: what the timers take on this processor.
#include "platform/perf_collector.h"
#include "platform/perf_host.h"
#include "platform/perf_rows.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace remix;
using namespace remix::perf;

namespace {
  void require(bool value, const std::string &message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message.c_str());
      std::exit(1);
    }
  }
  using rows::has;
  bool near(double a, double b, double by = 1e-3) { return std::abs(a - b) <= by; }
  uint64_t inTicks(double ms) { return uint64_t(ms / tickMilliseconds(1)); }
  const ZoneTimes::Zone *find(const ZoneTimes &times, std::string_view name) {
    for (const auto &zone : times.zones)
      if (name == zone.name)
        return &zone;
    return nullptr;
  }

  void nesting() {
    {
      Zone nobody("not recorded");
    }
    require(!takeZones(), "A thread that makes no frame records nothing");
    recordZones();
    ZoneRecorder &recorder = *zoneRecorder;
    // a 100 [b 30 + 20 [c 5], d 10], a second a of 50
    const auto a = recorder.open("a", 1000);
    const auto b = recorder.open("b", 1010);
    const auto c = recorder.open("c", 1012);
    recorder.close(c, 1017);
    recorder.close(b, 1040);
    const auto d = recorder.open("d", 1040);
    recorder.close(d, 1050);
    recorder.close(recorder.open("b", 1060), 1080);
    recorder.close(a, 1100);
    recorder.close(recorder.open("a", 2000), 2050);
    recorder.count("things", 3);
    recorder.count("things", 4);
    auto times = takeZones();
    require(times->zones.size() == 4 && !times->dropped, "One place for each name in a part");
    require(find(*times, "a")->ticks == 150 && find(*times, "a")->calls == 2 && find(*times, "b")->ticks == 50 &&
                find(*times, "b")->calls == 2 && find(*times, "c")->ticks == 5 && find(*times, "d")->ticks == 10,
            "Times and calls");
    require(find(*times, "a")->parent == ZoneTimes::none && times->zones[find(*times, "c")->parent].name[0] == 'b',
            "What is in what");
    require(times->counts.size() == 1 && times->counts[0].value == 7, "Counts add up");
    require(takeZones()->zones.empty() && takeZones()->counts.empty(), "Each frame begins at nothing");

    // Closed in another order than opened: the outer one takes the inner with it.
    const auto outer = recorder.open("outer", 10), inner = recorder.open("inner", 20);
    recorder.close(outer, 40);
    const auto later = recorder.open("later", 50);
    recorder.close(inner, 1000);
    recorder.close(later, 60);
    times = takeZones();
    require(find(*times, "inner")->ticks == 20 && find(*times, "outer")->ticks == 30 &&
                find(*times, "later")->ticks == 10,
            "A late end changes nothing");
    // Open across the end of a frame.
    Zone open("open");
    require(find(*takeZones(), "open")->calls == 1, "What is open ends with the frame");
    open.close();
    require(takeZones()->zones.empty(), "And its own end is ignored");

    // More names than there is room for: said, and the time stays with the part around.
    static char names[400][8];
    {
      Zone around("around");
      for (auto &name : names) {
        std::snprintf(name, sizeof(name), "%d", int(&name - names));
        Zone zone(name);
      }
      for (int i = 0; i < 40; ++i)
        recorder.open("deep", ticks());
    }
    times = takeZones();
    require(times->dropped > 100 && find(*times, "around"), "What found no room is counted");
    {
      Zone again("again");
    }
    times = takeZones();
    require(!times->dropped && times->zones.size() == 1, "The next frame has room again");

    std::shared_ptr<const ZoneTimes> elsewhere;
    std::thread([&] {
      Zone zone("on a worker");
      elsewhere = takeZones();
    }).join();
    require(!elsewhere, "Other threads record nothing");
  }

  HostFrame frame(double interval, double calls, double record, std::shared_ptr<const ZoneTimes> zones,
                  std::shared_ptr<const ZoneTimes> rendering) {
    HostFrame f;
    f.renderThread = true;
    f.interval = interval;
    f.total = f.present = 1;
    f.api = calls;
    f.waited.record = record;
    f.waited.began = 1;
    f.waited.ended = 1 + int64_t((record + 1) * 1e6);
    f.waited.scene = 1;
    f.zones = std::move(zones);
    f.waited.zones = std::move(rendering);
    return f;
  }
  // recording commands: surfaces [materials x3, meshes], shadow maps 0.2
  std::shared_ptr<const ZoneTimes> recording(double surfaces, double materials, double meshes) {
    auto out = std::make_shared<ZoneTimes>();
    const auto none = ZoneTimes::none;
    out->zones = {{partName(Part::Record), none, 1, inTicks(surfaces + 1)},
                  {"surfaces", 0, 1, inTicks(surfaces)},
                  {"materials", 1, 3, inTicks(materials)},
                  {"meshes", 1, 1, inTicks(meshes)},
                  {"shadow maps", 0, 1, inTicks(.2)}};
    out->counts = {{"new meshes", uint64_t(meshes * 100)}, {"surfaces in all", 15000}};
    return out;
  }

  void sums() {
    PartTable table;
    auto calls = std::make_shared<ZoneTimes>();
    calls->zones = {{"remixapi_CreateMesh", ZoneTimes::none, 12, inTicks(3)},
                    {"drawInstance", ZoneTimes::none, 700, inTicks(1)},
                    {"matching with mods", 1, 700, inTicks(.6)},
                    {partName(Part::Setup), ZoneTimes::none, 1, inTicks(1)},
                    {"copying the scene", 3, 1, inTicks(.7)}};
    const auto parts = table.read(frame(20, 5, 10, calls, recording(8, 3, 2)));
    double sum = 0;
    for (uint32_t id = 0; id < table.size(); ++id) {
      sum += table.self(parts, id);
      require(table.self(parts, id) > -1e-4, "Nothing inside a part is more than it: " + table.path(id));
    }
    double whole = 0;
    for (uint32_t id = 0; id < partCount; ++id)
      whole += parts.at(id);
    require(near(sum, whole, 1e-3) && near(whole, 20 + 11, 1e-3), "What each part has for itself adds up to the frame");
    const auto rowsOf = [&](Part part, const FrameParts *usual) {
      std::vector<std::string> lines;
      table.rows(lines, [] { return Row("Part"); }, parts, usual, {uint32_t(part)}, .5);
      return lines;
    };
    auto lines = rowsOf(Part::Record, nullptr);
    require(lines ==
                std::vector<std::string>{"[Part] path=\"recording commands\" ms=10.00 selfMs=1.80",
                                         "[Part] path=\"recording commands > surfaces\" ms=8.00 calls=1.00 selfMs=3.00",
                                         "[Part] path=\"recording commands > surfaces > materials\" ms=3.00 calls=3.00",
                                         "[Part] path=\"recording commands > surfaces > meshes\" ms=2.00 calls=1.00",
                                         "[Part] path=\"recording commands > smaller parts\" ms=0.20"},
            "Every part with what its own parts leave");
    const auto called = rowsOf(Part::Calls, nullptr);
    require(!rows::row(called, "Part", {"OpenRemix > CreateMesh\" ms=3.00 calls=12.00"}).empty() &&
                !rows::row(called, "Part", {"OpenRemix > DrawInstance\" ms=1.00 calls=700.00 selfMs=0.40"}).empty(),
            "Calls by kind and by what they do");
    require(!rows::row(rowsOf(Part::Setup, nullptr), "Part", {"Present > copying the scene\" ms=0.70"}).empty(),
            "The parts of Present");

    Usual usual;
    for (int i = 0; i < 200; ++i)
      usual.learn(table.read(frame(10, 1, 2, nullptr, recording(1, .1, 0))));
    lines = rowsOf(Part::Record, &usual.parts());
    require(!rows::row(lines, "Part", {"commands\" ms=10.00 usualMs=2.00"}).empty() &&
                !rows::row(lines, "Part", {"materials\" ms=3.00 usualMs=0.10"}).empty(),
            "The usual value beside every part");
    require(table.path(table.deepest(parts, usual.parts(), uint32_t(Part::Record))) == "recording commands > surfaces",
            "The part inside that has most of the time beyond the usual");
    // Rendered within the call: not twice.
    auto same = frame(20, 5, 10, nullptr, nullptr);
    same.renderThread = false;
    same.total = same.present = 13;
    require(near(table.read(same).at(size_t(Part::Setup)), 2, 1e-3), "Present without the rendering inside it");
  }

  // The host's own parts: [ai 4 [OpenRemix call 1], sound 2] of 14 ms with 3 ms of calls.
  void hosts() {
    PartTable table;
    auto zones = std::make_shared<ZoneTimes>();
    const char *ai = host::kept("ai"), *paths = host::kept("finding paths"), *sound = host::kept("sound");
    zones->zones = {
        {ai, ZoneTimes::none, 1, inTicks(4)},      {paths, 0, 1, inTicks(3)},
        {"remixapi_CreateMesh", 1, 2, inTicks(1)}, {"copying", 2, 2, inTicks(.5)},
        {sound, ZoneTimes::none, 1, inTicks(2)},   {"remixapi_CreateLight", ZoneTimes::none, 1, inTicks(2)}};
    const auto parts = table.read(frame(15, 3, 4, zones, nullptr));
    std::vector<std::string> lines;
    std::vector<uint32_t> ids(partCount);
    for (uint32_t i = 0; i < partCount; ++i)
      ids[i] = i;
    table.rows(lines, [] { return Row("Part"); }, parts, nullptr, ids, 0);
    require(near(parts.at(size_t(Part::Host)), 11) && near(parts.at(size_t(Part::Calls)), 3), "The host and its calls");
    require(!rows::row(lines, "Part", {"path=\"the host itself\" ms=11.00 selfMs=6.00"}).empty() &&
                !rows::row(lines, "Part", {"path=\"the host itself > ai\" ms=3.00"}).empty() &&
                !rows::row(lines, "Part", {"path=\"the host itself > ai > finding paths\" ms=2.00"}).empty() &&
                !rows::row(lines, "Part", {"path=\"the host itself > sound\" ms=2.00"}).empty(),
            "The host's own parts are without the calls made in them");
    require(!rows::row(lines, "Part", {"into OpenRemix > CreateMesh\" ms=1.00"}).empty() &&
                !rows::row(lines, "Part", {"into OpenRemix > CreateMesh > copying\" ms=0.50"}).empty(),
            "Those are with the other calls");
  }

  void slow() {
    PartTable table;
    std::vector<LaidOut> pictures;
    const auto add = [&](double interval, double surfaces, double materials, double meshes, bool slow = false) {
      LaidOut picture;
      picture.interval = interval;
      picture.slow = slow;
      picture.parts = table.read(
          frame(interval - surfaces - 2 + 1, 0, surfaces + 1, nullptr, recording(surfaces, materials, meshes)));
      for (uint32_t id = 0; id < partCount; ++id)
        picture.unknown -= picture.parts.at(id);
      picture.unknown += interval;
      pictures.push_back(std::move(picture));
    };
    const auto summary = [&] {
      std::vector<std::string> lines;
      groupRows(lines, table, pictures);
      return lines;
    };
    for (int i = 0; i < 960; ++i)
      add(10, 1, .5, .1);
    for (int i = 0; i < 40; ++i)
      add(30, 21, 15, 4, true);
    const auto lines = summary();
    require(!rows::row(lines, "Group", {"group=usual pictures=500 ms=10.00"}).empty(), "The usual picture");
    require(!rows::row(lines, "Group", {"group=slow pictures=40 ms=30.00 moreMs=20.00 moreTogetherMs=800"}).empty() &&
                !rows::row(lines, "Group", {"group=\"slowest 5 %\" pictures=50 ms=26.00"}).empty() &&
                !rows::row(lines, "Group", {"group=\"slowest 1 %\" pictures=10 ms=30.00"}).empty(),
            "How many and how much");
    require(has(rows::row(lines, "GroupPart"), "group=slow path=\"recording commands > surfaces > materials\" ms=15.00 "
                                               "usualMs=0.50 moreMs=14.50"),
            "The part that lost the most first");
    double sum = 0;
    for (const auto &line : lines)
      if (line.starts_with("[GroupPart] group=slow "))
        sum += std::stod(line.substr(line.find("moreMs=") + 7));
    require(near(sum, 20, .05), "The differences add up to the whole");
    require(!rows::row(lines, "GroupCount", {"group=slow name=\"new meshes\" value=400.00 usual=10.00"}).empty() &&
                rows::row(lines, "GroupCount", {"surfaces in all"}).empty(),
            "What there was more of, not what was as usual");
    pictures.resize(20);
    require(has(summary().at(0), "n/a: too few pictures\" pictures=20"), "Too few to say");
    pictures.insert(pictures.end(), 30, LaidOut{.interval = 9000, .parts = {}, .waited = true});
    require(has(summary().at(0), "pictures=20"), "Waits for shaders are not among them");
    pictures.clear();
    for (int i = 0; i < 100; ++i)
      add(10, 1, .5, .1);
    require(!rows::row(summary(), "Group", {"group=slow pictures=0"}).empty(), "None is said");
  }

  // The windows of the log: the lines are there, with the frame a pass time belongs to.
  void lines() {
    Collector collector;
    std::vector<std::string> lines;
    int64_t time = 1'000'000'000;
    RenderedFrame previous;
    const auto step = [&](uint64_t i, bool slow) {
      auto f = frame(slow ? 40 : 10, 1, slow ? 34 : 4, nullptr, recording(slow ? 32 : 2, slow ? 20 : 1, slow ? 5 : 0));
      f.thread = 1;
      f.waited.thread = 2;
      f.entered = time;
      auto rendered = f.waited;
      rendered.frame = i + 1;
      rendered.render = rendered.record + 1;
      rendered.began = time + 1'000'000;
      rendered.ended = rendered.began + int64_t((rendered.record + 1) * 1e6);
      f.waited = previous;
      f.waited.card = {.measured = i > 2, .busy = 8, .frame = i > 2 ? i - 2 : 0};
      previous = rendered;
      if (i > 2) { // two frames later, as the card's times come
        auto timings = std::make_unique<gpu::FrameTimings>();
        timings->frame = i - 2;
        gpu::PassTiming pass{};
        std::snprintf(pass.name, sizeof(pass.name), "Shadow rays");
        pass.selfMilliseconds = (i - 2) % 700 == 0 ? 9 : 2;
        timings->passes = {pass};
        timings->frameMilliseconds = pass.selfMilliseconds;
        collector.take(Passes{std::move(timings)});
      }
      collector.take(Frame{f, {}, {}});
      time += int64_t(f.interval * 1e6);
      collector.take(Picture{Picture::Rendered, i + 1, rendered.ended});
      if (i % 10 == 0)
        collector.addSample({.at = time,
                             .threads = {double(i) * 4, double(i) * 3},
                             .ids = {1, 2},
                             .process = double(i) * 9,
                             .faults = -1});
      for (auto &line : collector.advance(time, Level::Passes, 0))
        lines.push_back(std::move(line));
    };
    for (uint64_t i = 0; i < 3300; ++i)
      step(i, i + 1 == 1400); // frame 1400
    const auto row = [&](const char *tag, const std::vector<std::string> &parts) {
      return !rows::row(lines, tag, parts).empty();
    };
    require(row("Slow", {"frame=1400 ", "cause=\"recording commands > surfaces > materials\"", "passesTimed=yes"}),
            "The cause by its name");
    require(row("SlowPass", {"frame=1400 pass=\"Shadow rays\" ms=9.00 usualMs=2.0"}),
            "The pass times are this frame's own");
    require(row("SlowCount", {"name=\"new meshes\" value=500.00 usual=0."}) &&
                row("SlowCount", {"name=\"surfaces in all\" value=15000.00 usual=1"}),
            "What there was to do");
    require(row("SlowThread", {"thread=host", "ranMs=40.00"}) &&
                row("SlowThread", {"thread=\"all others\"", "pageFaults=n/a"}),
            "Processor time");
    require(row("Pass", {"name=\"Shadow rays\" ms=2.0"}), "The passes");
    // (The first sample of the stretch is a frame off.)
    require(row("Thread", {"thread=\"all others\" ranMs=2.0"}) || row("Thread", {"thread=\"all others\" ranMs=1.99"}),
            "The other threads");
    require(row("Thread", {"thread=render", "workMs=5.0", "ranMs=3.0"}) ||
                row("Thread", {"thread=render", "workMs=5.0", "ranMs=2.99"}),
            "The render thread's processor time against its wall time");
    require(row("Group", {"group=slow pictures=1 "}), "The slow ones of the stretch");
    // First the whole, then parts that add up to it.
    for (const std::string thread : {"host", "render"}) {
      double sum = 0, whole = 0, idle = 0;
      for (const auto &line : lines) {
        if (line.starts_with("[Report] number=2"))
          break;
        if (line.starts_with("[Thread] thread=" + thread)) {
          whole = std::stod(line.substr(line.find("frameMs=") + 8));
          idle = std::stod(line.substr(line.find("idleMs=") + 7));
        }
        if (line.starts_with("[Part] thread=" + thread) && std::count(line.begin(), line.end(), '>') == 0)
          sum += std::stod(line.substr(line.find(" ms=") + 4));
      }
      std::printf("%s: parts %.2f and %.2f idle of %.2f\n", thread.c_str(), sum, idle, whole);
      require(near(sum + idle, whole, .1), "The parts of a thread add up to the frame");
    }
  }

  // What a place that is measured costs while the log is off.
  void off() {
    constexpr int rounds = 20'000'000;
    const auto time = [](const char *what, auto &&work) {
      const uint64_t began = ticks();
      for (int i = 0; i < rounds; ++i)
        work(i);
      std::printf("%s: %.2f ns\n", what, tickMilliseconds(ticks() - began) * 1e6 / rounds);
    };
    time("a zone", [](int) {
      Zone zone("a");
      std::atomic_signal_fence(std::memory_order_seq_cst);
    });
    time("a timed step", [](int) { Timed step(Cause::Allocate); });
    time("a part of the host's", [](int) {
      host::begin("a");
      host::end();
    });
  }
  void cost() {
    std::puts("off:");
    off();
    std::puts("on:");
    remix::perf::recording = true;
    recordZones();
    constexpr int rounds = 2'000'000;
    const auto time = [](const char *what, auto &&work) {
      const uint64_t began = ticks();
      for (int i = 0; i < rounds; ++i)
        work(i);
      std::printf("%s: %.1f ns\n", what, tickMilliseconds(ticks() - began) * 1e6 / rounds);
    };
    for (int repeat = 0; repeat < 2; ++repeat) {
      time("a reading of the counter", [](int) {
        volatile uint64_t now = ticks();
        (void)now;
      });
      time("a zone", [](int) { Zone zone("a"); });
      time("a zone as the tenth of its part", [](int i) {
        static constexpr const char *names[] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
        Zone zone(i < 10 ? names[i] : "9");
      });
      time("two parts in a call that is timed", [](int) {
        Zone zone("call");
        Zone inside("first");
        inside.next("second");
      });
      time("a count", [](int) { count("things"); });
      time("processor time of the thread", [](int i) {
        if (i % 16 == 0)
          (void)threadMilliseconds();
      });
      takeZones();
    }
    std::puts("(processor time of the thread: every 16th only, times 16 for one)");
    std::vector<float> frames;
    for (int i = 0; i < 20000; ++i) {
      const uint64_t began = ticks();
      static constexpr const char *names[] = {"a", "b", "c", "d", "e", "f", "g", "h"};
      for (const char *outer : names) {
        Zone zone(outer);
        for (const char *inner : names)
          Zone inside(inner);
      }
      for (const char *name : names)
        count(name);
      const auto taken = takeZones();
      frames.push_back(float(tickMilliseconds(ticks() - began) * 1000));
    }
    const auto d = distribution(frames);
    std::printf("a frame of 72 zones and 8 counts, with taking them: p50 %.2f p99 %.2f max %.2f us\n", d.p50, d.p99,
                d.maximum);
  }
} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "cost") {
    cost();
    return 0;
  }
  nesting();
  sums();
  hosts();
  slow();
  lines();
}
