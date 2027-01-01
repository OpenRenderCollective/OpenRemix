// The displacement shells' builder (scene/relief_shell_builds.h): the nearest first, equal content once, what goes
// away or changes while it is built, the memory cap, and how far ahead of the camera it works. Made to run under a
// thread checker as well (-fsanitize=thread).
#include "scene/relief_shell_builds.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <stdexcept>

using namespace remix::scene::shell;

namespace {
  void check(bool ok, const char *what) {
    if (!ok)
      throw std::runtime_error(what);
  }

  // A bumpy grid of n x n quads; seed changes its content.
  Mesh grid(uint32_t n, float seed) {
    Mesh mesh;
    for (uint32_t y = 0; y <= n; ++y)
      for (uint32_t x = 0; x <= n; ++x)
        mesh.positions.push_back({float(x), float(y), std::sin(x * .7f + seed) * std::cos(y * .3f)});
    for (uint32_t y = 0; y < n; ++y)
      for (uint32_t x = 0; x < n; ++x) {
        const uint32_t a = y * (n + 1) + x;
        for (const uint32_t i : {a, a + 1, a + n + 1, a + 1, a + n + 2, a + n + 1})
          mesh.indices.push_back(i);
      }
    return mesh;
  }

  Builds::Read reader(std::weak_ptr<const Mesh> mesh, std::atomic<int> *reads = nullptr) {
    return [mesh, reads](Mesh &out) {
      if (reads)
        ++*reads;
      const auto held = mesh.lock();
      if (held)
        out = *held;
      return held != nullptr;
    };
  }

  void nearestFirst() {
    Builds builds;
    // The thread is held by a first one until the others wait.
    std::mutex gate;
    std::unique_lock closed(gate);
    std::vector<int> order; // written by the builder's thread, read after wait()
    const auto mesh = std::make_shared<const Mesh>(grid(4, 0));
    std::atomic<bool> started{false};
    builds.ask(1, 5, 0, [&](Mesh &out) {
      started = true;
      std::lock_guard open(gate);
      out = *mesh;
      return true;
    });
    builds.exchange(1, true);
    while (!started)
      std::this_thread::yield();
    for (const int i : {40, 10, 30, 20})
      builds.ask(uint64_t(i), float(i), 0, [&order, i](Mesh &out) {
        order.push_back(i);
        out = grid(4, float(i));
        return true;
      });
    builds.exchange(2, true);
    // A second instance of 40's is nearer in the same round; 10 is farther away in the next one.
    builds.ask(40, 1, 0, [&order](Mesh &out) { return order.push_back(40), out = grid(4, 40), true; });
    builds.exchange(3, true);
    builds.ask(40, 50, 0, [&order](Mesh &out) { return order.push_back(40), out = grid(4, 40), true; });
    builds.ask(10, 25, 1, [&order](Mesh &out) { return order.push_back(10), out = grid(4, 10), true; });
    builds.exchange(4, true);
    closed.unlock();
    builds.wait();
    check(order == std::vector<int>{40, 20, 10, 30}, "the nearest is not built first");
    check(builds.exchange(5, true).dropped.empty(), "dropped without a reason");
    // Built data is what build() gives, in the order it was built in.
    check(builds.front() && builds.front()->tickets == std::vector<Builds::Ticket>{1},
          "the first built is not in front");
    check(builds.front()->data == build(*mesh).data, "other data than build() gives");
    check(builds.statistics().pending == 5, "five wait to be handed over");
  }

  void equalOnce() {
    Builds builds;
    std::vector<std::shared_ptr<void>> released;
    const auto a = std::make_shared<const Mesh>(grid(6, 1)), b = std::make_shared<const Mesh>(grid(6, 1));
    builds.ask(1, 1, 0, reader(a));
    builds.ask(2, 2, 0, reader(b));
    builds.exchange(1, true);
    builds.wait();
    builds.exchange(2, true);
    check(builds.front() && builds.front()->tickets == std::vector<Builds::Ticket>{1, 2}, "equal content built twice");
    // Asked again while it is handed over: nothing is read again.
    std::atomic<int> reads{0};
    builds.ask(1, 1, 0, reader(a, &reads));
    builds.exchange(3, true);
    builds.wait();
    check(!reads, "asked for again on its way");
    Builds::Built settled;
    const size_t bytes = builds.front()->bytes();
    check(builds.reserve(bytes, released), "room for one");
    auto entry = builds.settle(std::make_shared<int>(1), 0x100, 3, settled);
    check(!builds.front() && settled.tickets.size() == 2 && entry->bytes == bytes && entry->address == 0x100,
          "settled with its tickets");
    // A later one is served by the cache.
    builds.ask(3, 1, 0, reader(a));
    builds.exchange(4, true);
    builds.wait();
    auto outcome = builds.exchange(5, true);
    check(outcome.ready.size() == 1 && outcome.ready[0].first == 3 && outcome.ready[0].second == entry &&
              !builds.front(),
          "the cache serves equal content");
    // Evicted: built again.
    outcome.ready.clear();
    entry.reset();
    builds.cache().setMaxBytes(bytes);
    check(builds.cache().room() == bytes, "an entry nothing uses leaves room");
    check(builds.reserve(bytes, released) && released.size() == 1, "evicted");
    builds.ask(4, 1, 0, reader(a));
    builds.exchange(6, true);
    builds.wait();
    builds.exchange(7, true);
    check(builds.front() && builds.front()->tickets == std::vector<Builds::Ticket>{4}, "built again after eviction");
    // Discarded (did not fit): built again too.
    builds.discard();
    builds.ask(4, 1, 0, reader(a));
    builds.exchange(8, true);
    builds.wait();
    builds.exchange(9, true);
    check(builds.front() != nullptr, "built again after it was discarded");
  }

  void goneAndUnsupported() {
    Builds builds;
    auto mesh = std::make_shared<const Mesh>(grid(3, 0));
    builds.ask(1, 1, 0, reader(mesh));
    mesh.reset();
    auto broken = std::make_shared<Mesh>(grid(3, 0));
    broken->indices[5] = 1000;
    builds.ask(2, 1, 0, reader(broken));
    builds.exchange(1, true);
    builds.wait();
    auto outcome = builds.exchange(2, true);
    check(outcome.dropped == std::vector<Builds::Ticket>{1}, "a mesh that is gone is dropped");
    check(outcome.unsupported == std::vector<Builds::Ticket>{2} && !builds.front(), "an index out of range");
    // Not asked for again: dropped, while the thread is busy with another.
    std::mutex gate;
    std::unique_lock closed(gate);
    builds.ask(3, 0, 0, [&](Mesh &) {
      std::lock_guard open(gate);
      return false;
    });
    builds.exchange(3, true);
    while (builds.statistics().pending != 1 || !builds.exchange(4, true).dropped.empty())
      std::this_thread::yield();
    std::atomic<int> reads{0};
    const auto kept = std::make_shared<const Mesh>(grid(3, 2));
    builds.ask(4, 9, 0, reader(kept, &reads));
    builds.exchange(5, true);
    bool dropped = false;
    for (uint64_t frame = 6; frame < 6 + Builds::patience + 16; ++frame)
      for (const auto ticket : builds.exchange(frame, true).dropped)
        dropped |= ticket == 4;
    closed.unlock();
    builds.wait();
    check(dropped && !reads, "a surface that left the reach is not built");
  }

  // clear() and the destructor do not wait for a large build, and nothing of it comes back.
  void cancelled() {
    const auto large = std::make_shared<const Mesh>(grid(700, 0)); // 980,000 triangles
    const auto start = std::chrono::steady_clock::now();
    (void)build(*large);
    const double whole = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("one thread: %.0f ns a triangle\n", whole * 1e9 / double(large->triangleCount()));
    std::vector<std::shared_ptr<void>> released;
    Builds builds;
    std::atomic<int> reads{0};
    builds.ask(1, 1, 0, reader(large, &reads));
    builds.exchange(1, true);
    while (!reads)
      std::this_thread::yield();
    builds.clear(released);
    builds.setWeldEpsilon(.001f);
    const auto small = std::make_shared<const Mesh>(grid(5, 0));
    builds.ask(2, 1, 0, reader(small));
    builds.exchange(2, true);
    builds.wait();
    builds.exchange(3, true);
    check(builds.front() && builds.front()->tickets == std::vector<Builds::Ticket>{2} &&
              builds.front()->key.weldEpsilon == .001f,
          "only what was asked for after clear() comes, with the new setting");
    builds.discard();
    check(!builds.front(), "nothing else");
  }

  // The renderer's part with meshes that come, go and are swapped, a small cap, partial uploads and setting changes.
  void stress(unsigned seed) {
    struct Surface {
      std::shared_ptr<const Mesh> mesh;
      Builds::Ticket ticket = 0;
      std::shared_ptr<Cache::Entry> shell;
    };
    std::mt19937 random(seed);
    const auto roll = [&](uint32_t n) { return uint32_t(random() % n); };
    Builds builds;
    builds.cache().setMaxBytes(bytesFor(20 * 20 * 2, 21 * 21) * 12);
    std::vector<Surface> scene(60);
    std::map<Builds::Ticket, std::pair<size_t, std::weak_ptr<const Mesh>>> targets;
    std::map<uint64_t, Mesh> contents; // address -> what was built there
    Builds::Ticket next = 0;
    uint64_t address = 0;
    size_t given = 0, cleared = 0;
    float epsilon = 0;
    std::vector<std::shared_ptr<void>> released;
    const auto give = [&](Builds::Ticket ticket, const std::shared_ptr<Cache::Entry> &entry) {
      const auto target = targets.find(ticket);
      if (target == targets.end())
        return;
      auto &surface = scene[target->second.first];
      if (const auto mesh = target->second.second.lock(); mesh && surface.mesh == mesh) {
        const auto &made = contents.at(entry->address);
        check(made.indices == mesh->indices && made.positions.size() == mesh->positions.size() &&
                  !std::memcmp(made.positions.data(), mesh->positions.data(), made.positions.size() * sizeof(Float3)),
              "a surface got another mesh's shell");
        surface.shell = entry;
        surface.ticket = 0;
        ++given;
      }
      targets.erase(target);
    };
    for (uint64_t frame = 1; frame < 1500; ++frame) {
      for (int k = 0; k < 2; ++k) {
        auto &surface = scene[roll(uint32_t(scene.size()))];
        surface = {};
        if (roll(4))
          surface.mesh = std::make_shared<const Mesh>(grid(4 + roll(17), float(roll(5))));
      }
      if (!roll(300)) {
        builds.clear(released);
        epsilon = roll(2) ? .001f : 0;
        builds.setWeldEpsilon(epsilon);
        targets.clear();
        for (auto &surface : scene)
          surface.shell.reset(), surface.ticket = 0;
        ++cleared;
      }
      for (size_t i = 0; i < scene.size(); ++i) {
        auto &surface = scene[i];
        if (!surface.mesh || surface.shell || roll(3))
          continue;
        if (!surface.ticket) {
          surface.ticket = ++next;
          targets[surface.ticket] = {i, surface.mesh};
        }
        builds.ask(surface.ticket, float(roll(100)), frame / 16, reader(surface.mesh));
      }
      auto outcome = builds.exchange(frame);
      check(outcome.unsupported.empty(), "every mesh here is supported");
      const auto forget = [&](Builds::Ticket ticket) {
        if (const auto target = targets.find(ticket); target != targets.end()) {
          if (auto &surface = scene[target->second.first]; surface.ticket == ticket)
            surface.ticket = 0;
          targets.erase(target);
        }
      };
      for (const auto ticket : outcome.dropped)
        forget(ticket);
      for (const auto &[ticket, entry] : outcome.ready)
        give(ticket, entry);
      if (auto *built = builds.front(); built && roll(2)) {
        check(built->key.weldEpsilon == epsilon, "built with an old setting");
        std::shared_ptr<const Mesh> source;
        for (const auto ticket : built->tickets)
          if (const auto target = targets.find(ticket); target != targets.end() && !source)
            source = target->second.second.lock();
        if (!source || !builds.reserve(built->bytes(), released)) {
          for (const auto ticket : built->tickets)
            forget(ticket);
          builds.discard();
        } else {
          check(built->data == build(*source, weldCell(*source, epsilon)).data, "other data than build() gives");
          contents[++address] = *source;
          Builds::Built settled;
          const auto entry = builds.settle(std::make_shared<int>(0), address, frame, settled);
          for (const auto ticket : settled.tickets)
            give(ticket, entry);
        }
      }
      check(builds.statistics().cache.bytes <= builds.cache().maxBytes(), "over the memory cap");
      released.clear();
      std::this_thread::sleep_for(std::chrono::microseconds(roll(4) * 100)); // the rest of the frame
    }
    std::printf("stress %u: %zu given, %zu clears, %zu built\n", seed, given, cleared, size_t(address));
    check(given > 50 && cleared > 0, "the stress run did next to nothing");
  }

  void reach() {
    Reach reach;
    float eye[3] = {0, 0, 0};
    reach.move(eye, 0, 100);
    check(std::fabs(reach.distance() - 110) < 1e-3f, "at rest: a tenth more");
    for (int i = 0; i < 10; ++i) {
      eye[0] += .3f; // 30 a second
      reach.move(eye, .01f, 100);
    }
    check(std::fabs(reach.distance() - 155) < .1f, "driving: a second and a half ahead");
    for (int i = 0; i < 10; ++i) {
      eye[0] += 5;
      reach.move(eye, .01f, 100);
    }
    check(std::fabs(reach.distance() - 210) < 1e-3f, "at most the distance once more");
    for (int i = 0; i < 1000; ++i)
      reach.move(eye, .01f, 100);
    check(reach.distance() < 110.1f, "it comes to rest again");
    eye[1] = 5000;
    reach.move(eye, .01f, 100);
    check(reach.distance() < 110.1f, "a cut is no speed");

    // Turned by 90 degrees about z, twice as long in its own x, moved by (10, 0, 0).
    const float model[16] = {0, 2, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 10, 0, 0, 1};
    const float low[3] = {0, 0, 0}, high[3] = {3, 1, 1}; // to x 9..10, y 0..6, z 0..1
    const float in[3] = {9.5f, 3, .5f}, out[3] = {13, 10, .5f};
    check(boxDistance(model, low, high, in) == 0, "inside the box");
    check(std::fabs(boxDistance(model, low, high, out) - 5) < 1e-4f, "distance to the turned box");
  }
} // namespace

int main() {
  try {
    reach();
    nearestFirst();
    equalOnce();
    goneAndUnsupported();
    cancelled();
    for (unsigned seed = 1; seed <= 4; ++seed)
      stress(seed);
  } catch (const std::exception &e) {
    std::fprintf(stderr, "FAILED: %s\n", e.what());
    return EXIT_FAILURE;
  }
  std::puts("displacement shell builder ok");
}
