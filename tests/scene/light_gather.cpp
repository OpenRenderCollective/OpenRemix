#include "scene/light_gather.h"
#include <algorithm>
#include <tuple>
#include <cstdio>
#include <cstdlib>
#include <random>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
} // namespace

// The gathered input must be what gathering everything gives (the spheres and
// the runs' lights with their dynamic flag, none without size), and the
// changes it names must cover every light that differs from last frame's.
int main() {
  using namespace remix::scene;
  std::mt19937 random(4242);
  auto list = [&](uint64_t id, size_t count) {
    auto lights = std::make_shared<std::vector<SphereLight>>(count);
    for (size_t i = 0; i < count; ++i) {
      auto &light = (*lights)[i];
      light.id = id * 1000 + i;
      light.triangle = 1;
      light.group = id;
      light.rank = uint32_t(i);
      light.radius = i % 9 == 4 ? 0.f : .5f; // some without size
      light.position[0] = float(random() % 1000);
      light.radiance[0] = float(1 + random() % 20);
    }
    return lights;
  };
  struct Source {
    std::shared_ptr<std::vector<SphereLight>> lights;
    std::shared_ptr<std::vector<SurfaceEmissionCache::Triangle>> reduction;
    bool animated = false, dynamic = false;
  };
  std::vector<Source> sources;
  for (uint64_t id = 1; id <= 12; ++id) {
    Source source{list(id, 4 + random() % 30)};
    source.reduction = std::make_shared<std::vector<SurfaceEmissionCache::Triangle>>(source.lights->size());
    for (size_t i = 0; i < source.lights->size(); ++i)
      (*source.reduction)[i].layout = id * 7919 + i;
    source.animated = id % 5 == 0;
    source.dynamic = id % 4 == 0;
    sources.push_back(source);
  }
  std::vector<SphereLight> spheres(6);
  for (size_t i = 0; i < spheres.size(); ++i) {
    spheres[i].id = 1 + i;
    spheres[i].radius = .1f;
    spheres[i].radiance[0] = 1;
  }
  LightGather gather;
  LightBvh::InputChanges changes;
  std::vector<SphereLight> previous, expected;
  SphereLight away;
  size_t sphereChanges = 0, sphereLayouts = 0;
  EmissionHistory history, expectedHistory;
  uint64_t hinted = 0;
  size_t removed = 0, appendedLights = 0;
  for (uint32_t frame = 0; frame < 600; ++frame) {
    // A sphere moves; now and then a run's list is replaced (an instance that
    // moved), by an equal one or a changed one; runs come and go.
    spheres[frame % spheres.size()].position[1] = float(frame % 13);
    if (frame % 7 == 0) {
      auto &source = sources[random() % sources.size()];
      auto copy = std::make_shared<std::vector<SphereLight>>(*source.lights);
      if (frame % 14 == 0)
        (*copy)[random() % copy->size()].position[2] += 1;
      source.lights = copy;
    }
    if (frame % 53 == 0)
      std::swap(sources[random() % sources.size()], sources[random() % sources.size()]);
    if (frame == 300) {
      // A dynamic run leaves for good (its lights with size stay, unlit).
      const auto last = std::find_if(sources.rbegin(), sources.rend(), [](const Source &s) { return s.dynamic; });
      for (const auto &light : *last->lights)
        removed += light.radius > 1e-8f;
      sources.erase(std::next(last).base());
    }
    if (frame == 200 || frame == 250) {
      // A dynamic run drawn for the first time: appended.
      Source source{list(40 + frame, 9)};
      source.reduction = std::make_shared<std::vector<SurfaceEmissionCache::Triangle>>(source.lights->size());
      source.dynamic = true;
      sources.push_back(source);
    }
    if (frame % 61 == 0) {
      auto added = spheres.back();
      added.id += 100;
      spheres.push_back(added);
    }
    // A sphere leaves for a while and returns; another is replaced by a new one.
    if (frame % 50 == 20)
      away = spheres[1], spheres.erase(spheres.begin() + 1);
    if (frame % 50 == 30)
      spheres.push_back(away);
    if (frame % 50 == 40)
      spheres[2].id += 1000;
    const bool spheresCame = frame % 61 == 0 || frame % 50 == 20 || frame % 50 == 30 || frame % 50 == 40;
    TraceFrame trace;
    for (const auto &source : sources)
      trace.emitters.push_back({source.lights, source.reduction, source.animated, source.dynamic});
    // The animated runs' emission goes through the history, smoothing it.
    history.begin(1, frame * .016, 1);
    expectedHistory.begin(1, frame * .016, 1);
    const bool emissive = frame < 500 || frame > 520;
    const auto &lights = gather.gather(spheres, trace, nullptr, history, {emissive, true}, changes);
    history.end();
    // The spheres are named by their places: compared without their identities.
    expected.assign(spheres.begin(), spheres.end());
    for (auto &light : expected)
      light.id = 0;
    if (emissive)
      for (const auto &source : sources)
        for (size_t i = 0; i < source.lights->size(); ++i) {
          auto light = (*source.lights)[i];
          light.dynamic = source.dynamic;
          if (source.animated)
            expectedHistory.apply(light, (*source.reduction)[i].layout);
          if (light.radius > 1e-8f)
            expected.push_back(light);
        }
    expectedHistory.end();
    // In any order; a dynamic run keeps its place while it is not drawn, and
    // its lights are then unlit (the run removed at frame 300 is one).
    auto order = [](std::vector<SphereLight> list) {
      std::sort(list.begin(), list.end(), [](const SphereLight &a, const SphereLight &b) {
        return std::tuple(a.group, a.id, a.position[1]) < std::tuple(b.group, b.id, b.position[1]);
      });
      return list;
    };
    std::vector<SphereLight> lit;
    size_t unlit = 0;
    size_t places = 0;
    std::vector<uint64_t> placeIds;
    for (const auto &light : lights)
      if (light.group == 0) {
        require(places == placeIds.size() && &light == &lights[places], "A sphere's place after the emitters");
        ++places;
        placeIds.push_back(light.id);
        if (light.radiance[0] != 0) {
          lit.push_back(light);
          lit.back().id = 0;
        }
      } else if (light.radiance[0] != 0)
        lit.push_back(light);
      else
        ++unlit, require(light.dynamic, "An unlit light that is not a dynamic run's");
    require(order(lit) == order(expected), "The gathered lights are not those of gathering everything");
    require(unlit == (frame >= 300 && frame < 500 ? removed : 0), "The run that left is not kept unlit");
    require(gather.sphereCount() == places && places >= spheres.size(), "The gather lost the sphere count");
    std::sort(placeIds.begin(), placeIds.end());
    require(std::adjacent_find(placeIds.begin(), placeIds.end()) == placeIds.end() && placeIds.front() != 0,
            "Two sphere places of one identity");
    // A sphere that comes, leaves or returns takes a place there is: the layout stays.
    if (spheresCame && frame > 0 && emissive && frame != 521) {
      ++sphereChanges;
      sphereLayouts += changes.previous != 0;
    }
    if (changes.previous) {
      ++hinted;
      require(changes.previous + 1 == changes.serial && lights.size() == previous.size() + changes.appended,
              "A hint for another input or size");
      appendedLights += changes.appended;
      for (size_t i = previous.size(); i < lights.size(); ++i)
        require(lights[i].dynamic, "An appended light that is not a dynamic run's");
      size_t r = 0;
      for (uint32_t i = 0; i < previous.size(); ++i) {
        while (r < changes.ranges.size() && changes.ranges[r].second <= i)
          ++r;
        const bool named = r < changes.ranges.size() && changes.ranges[r].first <= i;
        require(named || lights[i] == previous[i], "A changed light outside the named changes");
      }
    }
    previous = lights;
  }
  require(hinted > 400, "The gather rarely kept its layout");
  require(sphereLayouts + 2 >= sphereChanges, "Spheres that came and went changed the layout");
  require(appendedLights == 16, "New dynamic runs were not appended"); // two lists of 9, one light of each without size
  // Dynamic runs that leave for good (a level's, at the next one): while
  // they are few they keep their places, unlit; once their lights outweigh
  // the rest of the input they go, after a while.
  {
    LightGather levels;
    LightBvh::InputChanges levelChanges;
    EmissionHistory none;
    const auto level = [&](uint64_t first, size_t runs, size_t each) {
      TraceFrame trace;
      for (uint64_t id = first; id < first + runs; ++id) {
        auto lights = list(id, each);
        for (auto &light : *lights)
          light.radius = .5f;
        trace.emitters.push_back(
            {lights, std::make_shared<std::vector<SurfaceEmissionCache::Triangle>>(each), false, true});
      }
      return trace;
    };
    const TraceFrame old = level(1000, 6, 1000), next = level(2000, 2, 500), few = level(3000, 1, 100);
    const auto count = [&](const TraceFrame &trace) {
      none.begin(1, 0, 1);
      const size_t size = levels.gather({}, trace, nullptr, none, {true, false}, levelChanges).size();
      none.end();
      return size;
    };
    require(count(old) == 6000, "A level's dynamic runs were not gathered");
    require(count(next) == 7000, "Absent dynamic runs did not keep their places");
    size_t size = 0;
    for (int frame = 0; frame < 2000; ++frame)
      size = count(next);
    require(size == 1000, "Absent dynamic runs that outweigh the input stayed");
    // Fewer than the rest (and than kOtherLights): they stay.
    require(count(few) == 1100, "A new run was not appended");
    for (int frame = 0; frame < 2000; ++frame)
      size = count(next);
    require(size == 1100, "A few absent dynamic runs were dropped");
    std::printf("Light gather: a level's absent dynamic runs were dropped, a few kept\n");
  }
  // Lamps that ride along and are other lights to the host every frame, among
  // unlit places all over the map: each stays in one place, the nearest.
  {
    LightGather ride;
    LightBvh::InputChanges rideChanges;
    EmissionHistory none;
    const TraceFrame empty;
    const auto gatherRide = [&](const std::vector<SphereLight> &lights) {
      none.begin(1, 0, 1);
      auto result = ride.gather(lights, empty, nullptr, none, {true, false}, rideChanges);
      none.end();
      return result;
    };
    const auto lamp = [](uint64_t id, float x) {
      SphereLight light;
      light.id = id;
      light.radius = 2;
      light.radiance[0] = 1;
      light.position[0] = x;
      return light;
    };
    std::vector<SphereLight> map;
    for (uint64_t i = 0; i < 12; ++i)
      map.push_back(lamp(1 + i, 5000 + 1000 * float(i)));
    gatherRide(map); // their places are unlit from here on
    std::vector<uint64_t> places(4, 0);
    for (int frame = 0; frame < 200; ++frame) {
      std::vector<SphereLight> lamps;
      for (uint64_t i = 0; i < 4; ++i)
        lamps.push_back(lamp(1000 + 4 * uint64_t(frame) + i, 124 * float(i) + 2 * float(frame)));
      const auto lights = gatherRide(lamps);
      for (size_t i = 0; i < 4; ++i) {
        const auto found = std::find_if(lights.begin(), lights.end(), [&](const SphereLight &light) {
          return light.radiance[0] > 0 && light.position[0] == lamps[i].position[0];
        });
        require(found != lights.end(), "A riding lamp is missing");
        require(!frame || places[i] == found->id, "A riding lamp changed its place");
        places[i] = found->id;
      }
    }
    std::printf("Light gather: lamps named anew as they ride kept their places\n");
  }
  std::printf("Light gather: %zu of %zu sphere changes kept the layout\n", sphereLayouts, sphereChanges);
  std::printf("Light gather: %llu of 600 frames kept their layout and named their changes\n",
              (unsigned long long)hinted);
}
