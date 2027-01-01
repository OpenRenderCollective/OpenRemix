#pragma once

// Builds the shell data of SCCR displacement's layer 2 (scene/relief_shell.h) on a thread of its own, the nearest
// surface first, and keeps what is built until the renderer has room for it in a frame
// (docs/features/sccr-displacement.md). Standard library only.

#include "scene/relief_shell.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace remix::scene::shell {

  // How far from the camera shell data is wanted: the hand-off distance (rtx.displacement.shell.maxDistance), a tenth
  // more, and the way the camera goes while the data is made, at most the hand-off distance once more.
  class Reach {
  public:
    static constexpr float leadSeconds = 1.5f;
    // Once a frame. seconds: since the last call.
    void move(const float eye[3], float seconds, float maxDistance);
    float distance() const { return m_distance; }

  private:
    float m_eye[3] = {}, m_speed = 0, m_distance = 0;
    bool m_known = false;
  };

  // From a point to the axis-aligned box around a mesh's box under a column-major matrix (scene::Matrix).
  float boxDistance(const float *model, const float low[3], const float high[3], const float point[3]);

  // One thread (the renderer's) calls everything. What the builder's thread touches: the queue and the results under
  // m_mutex, and the Read functions, which it calls without it.
  class Builds {
  public:
    // A surface that waits for its shell data, as the renderer names it: never used twice.
    using Ticket = uint64_t;
    // Fills in the mesh, on the builder's thread; false when it is gone. Must not touch what other threads change.
    using Read = std::function<bool(Mesh &)>;
    // Built, and waiting to be handed over; tickets: every surface with this content that asked so far.
    struct Built {
      Key key;
      std::vector<uint32_t> data;
      std::vector<Ticket> tickets;
      size_t bytes() const { return data.size() * sizeof(uint32_t); }
    };
    // What became of tickets in an exchange().
    struct Outcome {
      std::vector<std::pair<Ticket, std::shared_ptr<Cache::Entry>>> ready; // another surface's data serves them
      std::vector<Ticket> unsupported;                                     // no shell can be built for the mesh
      std::vector<Ticket> dropped; // the mesh is gone, or nothing asked for a while: ask again if it is wanted
    };
    struct Statistics {
      uint32_t pending = 0; // asked for and not handed over yet
      Cache::Statistics cache;
    };
    // An asked surface that is not asked for again in this many exchanges is dropped (it left the reach).
    static constexpr uint64_t patience = 240;
    // The builder waits while so much built data has not been handed over.
    static constexpr size_t mostWaitingBytes = size_t(32) << 20;

    Builds() = default;
    ~Builds();
    Builds(const Builds &) = delete;
    Builds &operator=(const Builds &) = delete;

    Cache &cache() { return m_cache; }
    void setWeldEpsilon(float epsilon) { m_weldEpsilon = epsilon; }

    // Wants a surface's shell data, or renews that. round: the distances of one round (a pass over the scene) are of
    // the surface's instances, and the nearest counts; those of a later round replace them.
    void ask(Ticket ticket, float distance, uint64_t round, Read read);
    // Once a frame: hands this frame's asks to the thread (started by the first one) and takes its results. While the
    // thread has the lock all of that stays for the next frame, unless wait: it is a slow thread that may have lost
    // its processor just then, and no frame waits for it.
    Outcome exchange(uint64_t frame, bool wait = false);

    // The oldest built data (null: none). It stays there until settled one way or the other.
    Built *front() { return m_built.empty() ? nullptr : &m_built.front(); }
    // It is in the card's buffer payload at address: into the cache. The tickets that were waiting for it are given
    // the entry by the caller, from built (moved here, without the data).
    std::shared_ptr<Cache::Entry> settle(std::shared_ptr<void> payload, uint64_t address, uint64_t frame, Built &built);
    // It is not wanted after all, or does not fit under the cap.
    void discard();
    // Cache::reserve, and what it evicts can be built again.
    bool reserve(size_t bytes, std::vector<std::shared_ptr<void>> &released);

    // Forgets all of it, a build that is running too; the cache's payloads go to released.
    void clear(std::vector<std::shared_ptr<void>> &released);
    Statistics statistics() const;
    // Blocks until nothing is queued or being built, or the thread waits for room (tests).
    void wait();

  private:
    struct Ask {
      Read read;
      float distance = 0;
      uint64_t round = 0, renewed = 0;
    };
    struct Done {
      enum class What { Built, Known, Unsupported, Gone } what = What::Gone;
      Ticket ticket = 0;
      Key key;
      std::vector<uint32_t> data;
    };
    void work();
    Built takeFront();

    // The caller's thread only.
    Cache m_cache;
    std::deque<Built> m_built;
    std::unordered_set<Ticket> m_onTheWay; // of m_built
    std::vector<std::pair<Ticket, Ask>> m_asks;
    uint32_t m_pending = 0;
    // For the next exchange(): bytes that were handed over, their memory, and keys that can be built again.
    size_t m_handed = 0;
    std::vector<std::vector<uint32_t>> m_handedData;
    std::vector<Key> m_forgotten;

    // Both.
    std::mutex m_mutex;
    std::condition_variable m_wake, m_idle;
    std::unordered_map<Ticket, Ask> m_queue;
    std::vector<Done> m_done;
    std::vector<std::vector<uint32_t>> m_spent; // handed over: freed here, not in a frame
    // Built and neither discarded nor evicted since: not built twice.
    std::unordered_set<Key, KeyHash> m_known;
    float m_weldEpsilon = 0, m_queueWeld = 0;
    size_t m_waitingBytes = 0; // of m_done and m_built
    uint64_t m_epoch = 0;      // clear() starts another: results of an older one are thrown away
    Ticket m_current = 0;      // being built
    bool m_busy = false, m_stop = false;
    std::atomic<bool> m_cancel{false}; // the build that is running is not wanted
    std::thread m_thread;
  };

} // namespace remix::scene::shell
