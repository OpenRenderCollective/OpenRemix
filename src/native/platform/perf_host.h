#pragma once
#include <cstdint>

// The host's own parts, counts and marks in the performance log, as it names
// them through the API (remixapi_BeginPerformancePartEXT and so on). Nothing of
// this waits for a lock or asks for memory; while the log is off it returns at
// once.
namespace remix::perf::host {
  // The same pointer for the same text, for the life of the program, so that it
  // can stand where the log's other names are literals. Cut off after 63
  // letters. Once there is no room, all new ones share "other parts of the host".
  const char *kept(const char *name);
  bool isKept(const char *name); // whether it came from there

  // On the thread that calls Present: a part of the frame, nested. On any other:
  // work beside the frames, held against the slow ones; there only the outermost
  // part counts.
  void begin(const char *name);
  void end();
  // Any thread. What others count goes to the next frame, at takeCounts.
  void count(const char *name, uint64_t value);
  void takeCounts(); // on the thread that calls Present, before takeZones
  // section: a report of its own begins here, under this name.
  void mark(const char *text, bool section);
} // namespace remix::perf::host
