// The parts of a frame by name: zones as they nest and close, sums that add
// up with "not named", usual values, and the summary of slow pictures. With
// "cost" as the argument: what the timers take on this processor.
#include "platform/perf_collector.h"
#include "platform/perf_text.h"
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
  bool has(const std::string &text, const char *part) { return text.find(part) != text.npos; }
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
    const auto text = table.text(parts, nullptr, uint32_t(Part::Record), .5);
    std::puts(text.c_str());
    require(text == "recording commands 10.0 [surfaces 8.0 [materials x3 3.0, meshes 2.0, not named 3.0], "
                    "smaller 0.2, not named 1.8]",
            "Every sum with what it leaves");
    const auto called = table.text(parts, nullptr, uint32_t(Part::Calls), .5);
    std::puts(called.c_str());
    require(called == "the game's calls into OpenRemix 5.0 [CreateMesh x12 3.0, DrawInstance x700 1.0 "
                      "[matching with mods x700 0.6, not named 0.4], not named 1.0]",
            "Calls by kind and by what they do");
    require(has(table.text(parts, nullptr, uint32_t(Part::Setup), .5), "[copying the scene 0.7, not named 0.3"),
            "The parts of Present");

    Usual usual;
    for (int i = 0; i < 200; ++i)
      usual.learn(table.read(frame(10, 1, 2, nullptr, recording(1, .1, 0))));
    const auto compared = table.text(parts, &usual.parts(), uint32_t(Part::Record), .5);
    std::puts(compared.c_str());
    require(has(compared, "recording commands 10.0 (usually 2.0) [surfaces 8.0 (usually 1.0) [materials x3 3.0 "
                          "(usually 0.1), meshes 2.0 (usually 0.0), not named 3.0]"),
            "The usual value beside every part");
    require(table.path(table.deepest(parts, usual.parts(), uint32_t(Part::Record))) == "recording commands > surfaces",
            "The part inside that has most of the time beyond the usual");
    // Rendered within the call: not twice.
    auto same = frame(20, 5, 10, nullptr, nullptr);
    same.renderThread = false;
    same.total = same.present = 13;
    require(near(table.read(same).at(size_t(Part::Setup)), 2, 1e-3), "Present without the rendering inside it");
  }

  void slow() {
    PartTable table;
    std::vector<LaidOut> pictures;
    const auto add = [&](double interval, double surfaces, double materials, double meshes) {
      LaidOut picture;
      picture.interval = interval;
      picture.parts = table.read(
          frame(interval - surfaces - 2 + 1, 0, surfaces + 1, nullptr, recording(surfaces, materials, meshes)));
      for (uint32_t id = 0; id < partCount; ++id)
        picture.unknown -= picture.parts.at(id);
      picture.unknown += interval;
      pictures.push_back(std::move(picture));
    };
    for (int i = 0; i < 950; ++i)
      add(10, 1, .5, .1);
    for (int i = 0; i < 50; ++i)
      add(30, 21, 15, 4);
    const auto text = slowText(table, pictures);
    std::puts(text.c_str());
    require(has(text, "1000 pictures, the usual one (mean of the middle half) 10.00 ms"), "The usual picture");
    require(has(text, "over 16.7 ms: 50, mean 30.00 ms, longer than the usual by 1000 ms together") &&
                has(text, "the worst 5 %: 50, mean 30.00 ms"),
            "How many and how much");
    require(has(text, "a picture: recording commands > surfaces > materials +14.50 (15.00, usually 0.50); recording "
                      "commands > surfaces > meshes +3.90 (4.00, usually 0.10); recording commands > surfaces, not "
                      "named +1.60 (2.00, usually 0.40); everything else "),
            "The part that lost the most first");
    require(has(text, "everything else +0.00") || has(text, "everything else -0.00"),
            "The differences add up to the whole");
    require(has(text, "more to do, a picture: new meshes 400 (usually 10)"), "What there was more of");
    require(!has(text, "surfaces in all"), "Not what was as usual");
    require(amountText("bytes copied", 12.5 * 1048576) == "12.5 MB" && amountText("bytes copied", 512) == "0.5 KB" &&
                amountText("surfaces", 15000) == "15000" && amountText("surfaces", .16) == "0.16",
            "Amounts");
    pictures.resize(20);
    require(has(slowText(table, pictures), "n/a: only 20 pictures"), "Too few to say");
    pictures.insert(pictures.end(), 30, LaidOut{.interval = 9000, .waited = true});
    require(has(slowText(table, pictures), "n/a: only 20 pictures"), "Waits for shaders are not among them");
    pictures.resize(20);
    pictures.clear();
    for (int i = 0; i < 100; ++i)
      add(10, 1, .5, .1);
    require(has(slowText(table, pictures), "over 16.7 ms: none"), "None is said");
  }

  // The windows of the log: the lines are there, with the frame a pass time belongs to.
  void lines() {
    Collector collector;
    std::vector<Line> lines;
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
      for (auto &line : collector.advance(time, false, 0))
        lines.push_back(std::move(line));
    };
    for (uint64_t i = 0; i < 3300; ++i)
      step(i, i + 1 == 1400); // frame 1400
    const auto line = [&](const char *tag) {
      for (const auto &l : lines)
        if (l.text.starts_with(tag))
          return l.text;
      return std::string();
    };
    const auto spike = line("[Spike]");
    std::puts(spike.c_str());
    require(has(spike, "frame=1400 ") && has(spike, "cause=\"recording commands > surfaces > materials\""),
            "The cause by its name");
    require(has(spike, "Shadow rays 9.00 (usually 2.0"), "The pass times are this frame's own");
    require(has(spike, "to do in it: new meshes 500 (usually 0.01), surfaces in all 15000 (usually 15000)"),
            "What there was to do");
    require(has(spike, "the game's thread ran 40 of the ") && has(spike, "page faults n/a"), "Processor time");
    for (const char *tag : {"[PerfParts]", "[PerfSlow]", "[PerfPasses]"}) {
      std::puts(line(tag).c_str());
      require(!line(tag).empty(), std::string("The line ") + tag);
    }
    require(has(line("[PerfPasses]"), "ShadowRays=2.00/2.00"), "The largest passes");
    // (The first sample of the stretch is a frame off.)
    const auto parts = line("[PerfParts]");
    require(has(parts, "all other threads together 1.99") || has(parts, "all other threads together 2.0"),
            "The other threads");
    require(has(parts, "the render thread ran 2.99 of the 5.01 it had work") ||
                has(parts, "the render thread ran 3.00 of the 5.01 it had work"),
            "The render thread's processor time against its wall time");
    require(has(line("[PerfSlow]"), "over 16.7 ms: 1, "), "The slow ones of the stretch");
  }

  void cost() {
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
  slow();
  lines();
}
