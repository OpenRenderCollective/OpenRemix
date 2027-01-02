// The watchdog of the performance log: what it says about a thread that is
// gone, one that sleeps, a lock that is kept and a host that asks for nothing;
// that it needs no memory for it; and that it still writes when the heap hangs.
#include "platform/perf_log.h"
#include "platform/render_thread.h"
#include "platform/watchdog.h"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

using namespace remix;
using namespace std::chrono_literals;

#if defined(_WIN32)
extern "C" __declspec(dllimport) __declspec(noreturn) void __stdcall ExitThread(unsigned long);
#endif

// The heap of this program: counted, and on request it hangs as a damaged one
// does, its lock taken by a thread that no longer exists.
namespace {
  std::atomic<uint64_t> allocations{0};
  std::atomic<bool> heapHangs{false};
  void *take(size_t size) {
    ++allocations;
    while (heapHangs)
      std::this_thread::sleep_for(1ms);
    if (void *memory = std::malloc(size ? size : 1))
      return memory;
    throw std::bad_alloc();
  }
  void give(void *memory) {
    while (heapHangs)
      std::this_thread::sleep_for(1ms);
    std::free(memory);
  }
} // namespace
void *operator new(size_t size) { return take(size); }
void *operator new[](size_t size) { return take(size); }
void operator delete(void *memory) noexcept { give(memory); }
void operator delete[](void *memory) noexcept { give(memory); }
void operator delete(void *memory, size_t) noexcept { give(memory); }
void operator delete[](void *memory, size_t) noexcept { give(memory); }

namespace {
  watch::Watchdog dog;
  watch::Text text;
  void require(bool value, const char *what) {
    if (!value) {
      heapHangs = false;
      std::fprintf(stderr, "Watchdog test failed: %s\n%.*s\n", what, int(text.view().size()), text.view().data());
      std::fflush(stderr);
      std::_Exit(1);
    }
  }
  uint64_t seconds(double value) { return uint64_t(value * 1000 / tickMilliseconds(1)); }
  bool has(std::string_view part) { return text.view().find(part) != std::string_view::npos; }
  // What it says when it looks this much later.
  void look(double later) {
    text.clear();
    const uint64_t before = allocations;
    dog.look(ticks() + seconds(later), text);
    require(allocations == before, "It allocates");
  }
  // The calls of every thread, one thread a look. Only Windows has them.
  std::string calls(double later) {
    std::string all;
    for (int i = 0; i < 1000; ++i) {
      look(later);
      if (text.view().empty())
        return all;
      all += text.view();
    }
    require(false, "The calls come to an end");
    return all;
  }
  void show(const char *title) { std::printf("--- %s\n%.*s", title, int(text.view().size()), text.view().data()); }
  [[noreturn]] void endThisThread() {
#if defined(_WIN32)
    ExitThread(0xC0000374);
#elif defined(__linux__)
    syscall(SYS_exit, 0); // nothing is unwound, no lock let go
#else
    pthread_exit(nullptr);
#endif
    std::abort();
  }

  void quiet() {
    dog.start(ticks());
    {
      watch::Presenting present;
    }
    look(1);
    require(text.view().empty(), "Nothing to say");
    look(12);
    show("a host that is paused");
    require(has("the host has not asked for a picture for 1") && !has("thread "), "A pause is no fault");
    look(25);
    require(text.view().empty(), "Said once");
    {
      watch::Presenting present;
    }
    look(1);
    require(has("the host asks for pictures again, after "), "And once that it is over");
    look(2);
    require(text.view().empty(), "Then nothing");
  }

  void sleeping() {
    RenderThread thread;
    std::atomic<bool> go{false};
    std::thread host([&] {
      watch::Presenting present;
      thread.submit([&] {
        watch::step("scene preparation");
        while (!go)
          std::this_thread::sleep_for(1ms);
      });
      thread.wait();
    });
    while (watch::renderJob.waiting || !watch::renderJob.submitted)
      std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(20ms);
    look(3);
    require(text.view().empty(), "Not yet");
    look(11);
    show("a render thread that sleeps");
    require(has("a call of Present does not come back, for 11."), "What hangs, and for how long");
    require(has("taken up, not finished, for 11.") && has("1 handed over, 0 finished"), "The frame");
    require(has(", the render thread: exists; last step \"scene preparation\" 11.") &&
                has("not in a wait we know of: working, or held up in its step"),
            "The thread that sleeps, by its step");
    require(has(", the caller of Present: exists; last step \"Present\"") &&
                has("waits for the render thread to finish its frame, for 11."),
            "Who waits for it");
    require(has("the API lock free") && !has("FOUND"), "Nothing made up");
    const auto stands = calls(20);
    std::printf("--- where they stand\n%s", stands.c_str());
#if defined(_WIN32)
    require(stands.find("[Stop] calls of thread ") != stands.npos && stands.find(" < the program+0x") != stands.npos,
            "The calls of the thread that sleeps");
    require(stands.find("[Stop] these were the calls of all threads") != stands.npos, "Also of those not in the list");
#endif
    look(20);
    require(text.view().empty(), "Said once");
    go = true;
    host.join();
    look(1);
    show("over");
    require(has("over after 1"), "And once that it is over, with its length");
  }

  void locks() {
    watch::Mutex<std::recursive_mutex> api{watch::Lock::Api};
    std::atomic<bool> go{false};
    std::thread keeper([&] {
      const watch::Enter here("the mod loader");
      std::lock_guard outer(api);
      std::lock_guard inner(api);
      watch::step("reading a mod");
      while (!go)
        std::this_thread::sleep_for(1ms);
    });
    while (!watch::holders[0].thread)
      std::this_thread::sleep_for(1ms);
    std::thread waiter([&] {
      const watch::Enter here("the other");
      std::lock_guard lock(api);
    });
    std::this_thread::sleep_for(20ms);
    look(12);
    show("a lock that is kept");
    require(has("the API lock is not let go") && has("the API lock held by thread ") && has("(the mod loader) for 1"),
            "Who holds it");
    require(has(", the other: exists;") && has("waits for the API lock, for 1"), "Who waits for it");
    go = true;
    keeper.join();
    waiter.join();
    require(!watch::holders[0].thread, "Free again");
    look(0);
  }

  void gone() {
    auto *thread = new RenderThread; // never ended: nothing can join it
    std::thread([thread] {
      watch::Presenting present;
      thread->submit([] {
        watch::step("copying to the card");
        endThisThread();
      });
      thread->wait();
    }).detach();
    std::this_thread::sleep_for(200ms);
    look(0); // notices it
    look(11);
    show("a render thread that is gone");
    require(has("FOUND: the render thread (thread ") && has("ended without returning, during \"copying to the card\""),
            "A thread that ended itself is named");
    require(has(", the render thread: HAS ENDED, noticed 1"), "In the list as well");
  }

  // The same through the log: the writer hangs in the heap, the file still gets it.
  void heap(const std::filesystem::path &directory) {
    const auto path = directory / "performance.log";
    const std::string name = path.string();
    perf::recording = false;
    require(perf::log().start(path), "The log starts");
    perf::log().push(perf::Note{"[Start] before"});
    perf::log().flush();
    heapHangs = true;
    std::this_thread::sleep_for(12s);
    static char contents[65536];
    // (stdio takes its buffer from malloc itself, which still works here.)
    std::FILE *file = std::fopen(name.c_str(), "rb");
    require(file, "The file is there");
    const size_t size = std::fread(contents, 1, sizeof(contents), file);
    const std::string_view found(contents, size);
    std::printf("--- the file while the heap hangs\n%.*s", int(size), contents);
    require(found.find("[Start] before\n") != found.npos && found.find("] [Stop] ") != found.npos &&
                found.find("FOUND: the render thread") != found.npos,
            "The watchdog writes while the heap hangs");
    require(found.find("the writer of this log: exists; last step \"putting together") != found.npos,
            "And says that the writer hangs");
    require(found.back() == '\n', "Whole lines");
    heapHangs = false;
  }
} // namespace

int main(int argc, char **argv) {
  perf::recording = true; // steps, waits and holders are noted only then
  quiet();
  sleeping();
  locks();
  gone();
  heap(argc > 1 ? argv[1] : "watchdog-test");
  std::fflush(stdout);
  std::_Exit(0); // threads that hang are left behind
}
