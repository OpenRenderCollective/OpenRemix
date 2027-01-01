#include "scene/relief_shell_builds.h"

#include <algorithm>
#if defined(_WIN32)
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void *thread, int priority);
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace remix::scene::shell {

  namespace {
    // Below every thread of the game and of ours. (Not Windows' idle class: a thread that never gets a turn could
    // hold a lock of the memory allocator that a frame waits for.)
    void lowestPriority() {
#if defined(_WIN32)
      SetThreadPriority(GetCurrentThread(), -2); // THREAD_PRIORITY_LOWEST
#elif defined(__linux__)
      (void)setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 19);
#endif
    }
  } // namespace

  void Reach::move(const float eye[3], float seconds, float maxDistance) {
    maxDistance = std::max(maxDistance, 0.f);
    if (m_known && seconds > 0) {
      const float step = std::hypot(eye[0] - m_eye[0], eye[1] - m_eye[1], eye[2] - m_eye[2]);
      // A cut to another place is no speed.
      const float speed = step <= std::max(maxDistance * .25f, 1e-3f) ? step / std::max(seconds, 1e-3f) : 0.f;
      // Up at once, down within about a second.
      m_speed = std::max(speed, m_speed * std::exp(-std::min(seconds, 1.f) * 2));
    }
    m_known = std::isfinite(eye[0] + eye[1] + eye[2]);
    std::copy_n(eye, 3, m_eye);
    if (!std::isfinite(m_speed))
      m_speed = 0;
    m_distance = maxDistance * 1.1f + std::min(m_speed * leadSeconds, maxDistance);
  }

  float boxDistance(const float *model, const float low[3], const float high[3], const float point[3]) {
    float squared = 0;
    for (int c = 0; c < 3; ++c) {
      float centre = model[12 + c], extent = 0;
      for (int k = 0; k < 3; ++k) {
        centre += model[k * 4 + c] * (low[k] + high[k]) * .5f;
        extent += std::fabs(model[k * 4 + c]) * (high[k] - low[k]) * .5f;
      }
      const float outside = std::max(std::fabs(point[c] - centre) - extent, 0.f);
      squared += outside * outside;
    }
    return std::sqrt(squared);
  }

  Builds::~Builds() {
    {
      std::lock_guard lock(m_mutex);
      m_stop = true;
      m_cancel.store(true, std::memory_order_relaxed);
    }
    m_wake.notify_all();
    if (m_thread.joinable())
      m_thread.join();
  }

  void Builds::ask(Ticket ticket, float distance, uint64_t round, Read read) {
    if (!m_onTheWay.contains(ticket))
      m_asks.push_back({ticket, {std::move(read), std::isfinite(distance) ? distance : kInfinity, round, 0}});
  }

  Builds::Outcome Builds::exchange(uint64_t frame, bool wait) {
    Outcome out;
    std::vector<Done> done;
    std::vector<Read> gone; // destroyed without the lock
    bool wake = false;
    {
      std::unique_lock lock(m_mutex, std::defer_lock);
      if (wait)
        lock.lock();
      else if (!lock.try_lock())
        return out;
      m_waitingBytes -= std::exchange(m_handed, 0);
      wake = !m_handedData.empty();
      for (auto &data : m_handedData)
        m_spent.push_back(std::move(data));
      m_handedData.clear();
      for (const auto &key : m_forgotten)
        m_known.erase(key);
      m_forgotten.clear();
      if (!m_thread.joinable() && !m_asks.empty())
        m_thread = std::thread([this] { work(); });
      done.swap(m_done);
      for (auto &[ticket, ask] : m_asks) {
        if (ticket == m_current ||
            std::any_of(done.begin(), done.end(), [&, id = ticket](const Done &one) { return one.ticket == id; }))
          continue;
        ask.renewed = frame;
        const auto [at, added] = m_queue.try_emplace(ticket);
        auto &queued = at->second;
        if (!added && queued.round == ask.round)
          ask.distance = std::min(ask.distance, queued.distance);
        gone.push_back(std::move(queued.read));
        queued = std::move(ask);
      }
      m_queueWeld = m_weldEpsilon;
      if (frame % 16 == 0)
        for (auto it = m_queue.begin(); it != m_queue.end();) {
          if (it->second.renewed + patience >= frame) {
            ++it;
            continue;
          }
          out.dropped.push_back(it->first);
          gone.push_back(std::move(it->second.read));
          it = m_queue.erase(it);
        }
      m_pending = uint32_t(m_queue.size()) + (m_current != 0);
      wake |= !m_queue.empty();
    }
    m_asks.clear();
    if (wake)
      m_wake.notify_one();
    for (auto &one : done) {
      switch (one.what) {
      case Done::What::Unsupported:
        out.unsupported.push_back(one.ticket);
        break;
      case Done::What::Gone:
        out.dropped.push_back(one.ticket);
        break;
      case Done::What::Built:
        m_built.push_back({one.key, std::move(one.data), {one.ticket}});
        m_onTheWay.insert(one.ticket);
        break;
      case Done::What::Known: {
        const auto waiting =
            std::find_if(m_built.begin(), m_built.end(), [&](const Built &built) { return built.key == one.key; });
        if (waiting != m_built.end()) {
          waiting->tickets.push_back(one.ticket);
          m_onTheWay.insert(one.ticket);
        } else if (auto entry = m_cache.find(one.key, frame))
          out.ready.emplace_back(one.ticket, std::move(entry));
        else
          out.dropped.push_back(one.ticket); // Evicted since: built again when asked.
        break;
      }
      }
    }
    return out;
  }

  std::shared_ptr<Cache::Entry> Builds::settle(std::shared_ptr<void> payload, uint64_t address, uint64_t frame,
                                               Built &built) {
    built = takeFront();
    const size_t bytes = built.bytes();
    m_handed += bytes;
    m_handedData.push_back(std::move(built.data));
    return m_cache.insert(built.key, std::move(payload), address, bytes, frame);
  }

  Builds::Built Builds::takeFront() {
    Built built = std::move(m_built.front());
    m_built.pop_front();
    for (const auto ticket : built.tickets)
      m_onTheWay.erase(ticket);
    return built;
  }

  void Builds::discard() {
    Built built = takeFront();
    m_handed += built.bytes();
    m_handedData.push_back(std::move(built.data));
    m_forgotten.push_back(built.key);
  }

  bool Builds::reserve(size_t bytes, std::vector<std::shared_ptr<void>> &released) {
    return m_cache.reserve(bytes, released, &m_forgotten);
  }

  void Builds::clear(std::vector<std::shared_ptr<void>> &released) {
    m_cache.clear(released);
    m_built.clear();
    m_asks.clear();
    m_onTheWay.clear();
    m_forgotten.clear();
    m_handedData.clear();
    m_handed = 0;
    m_pending = 0;
    std::unordered_map<Ticket, Ask> queue; // destroyed without the lock, as the results
    std::vector<Done> done;
    std::lock_guard lock(m_mutex);
    queue.swap(m_queue);
    done.swap(m_done);
    m_known.clear();
    m_waitingBytes = 0;
    ++m_epoch;
    m_current = 0;
    if (m_busy)
      m_cancel.store(true, std::memory_order_relaxed);
  }

  Builds::Statistics Builds::statistics() const {
    Statistics s;
    s.pending = m_pending + uint32_t(m_built.size());
    s.cache = m_cache.statistics();
    return s;
  }

  void Builds::wait() {
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [&] { return !m_busy && (m_queue.empty() || m_waitingBytes >= mostWaitingBytes); });
  }

  void Builds::work() {
    lowestPriority();
    std::unique_lock lock(m_mutex);
    for (;;) {
      if (m_queue.empty() || m_waitingBytes >= mostWaitingBytes)
        m_idle.notify_all();
      m_wake.wait(lock, [&] {
        return m_stop || !m_spent.empty() || (!m_queue.empty() && m_waitingBytes < mostWaitingBytes);
      });
      if (m_stop)
        return;
      if (!m_spent.empty()) {
        std::vector<std::vector<uint32_t>> spent;
        spent.swap(m_spent);
        lock.unlock();
        spent.clear();
        lock.lock();
        continue;
      }
      const auto nearest = std::min_element(m_queue.begin(), m_queue.end(), [](const auto &a, const auto &b) {
        return a.second.distance != b.second.distance ? a.second.distance < b.second.distance : a.first < b.first;
      });
      Done done;
      done.ticket = m_current = nearest->first;
      Read read = std::move(nearest->second.read);
      m_queue.erase(nearest);
      const float epsilon = m_queueWeld;
      const uint64_t epoch = m_epoch;
      m_busy = true;
      m_cancel.store(false, std::memory_order_relaxed);
      lock.unlock();
      try {
        Mesh mesh;
        if (read && read(mesh)) {
          read = nullptr; // (what it holds of the scene)
          if (!supported(mesh) || mesh.indices.empty())
            done.what = Done::What::Unsupported;
          else {
            done.key = keyOf(mesh, epsilon);
            lock.lock();
            const bool known = m_known.contains(done.key);
            lock.unlock();
            done.what = known ? Done::What::Known : Done::What::Built;
            if (!known) {
              done.data = build(mesh, weldCell(mesh, epsilon), &m_cancel).data;
              if (done.data.empty())
                done.what = Done::What::Gone; // cancelled
            }
          }
        }
      } catch (...) {
        // Out of memory: the surface keeps layer 1, and asks again.
        done.what = Done::What::Gone;
        done.data = {};
      }
      read = nullptr;
      lock.lock();
      m_busy = false;
      if (epoch != m_epoch)
        continue;
      m_current = 0;
      if (done.what == Done::What::Built) {
        m_known.insert(done.key);
        m_waitingBytes += done.data.size() * sizeof(uint32_t);
      }
      m_done.push_back(std::move(done));
    }
  }

} // namespace remix::scene::shell
