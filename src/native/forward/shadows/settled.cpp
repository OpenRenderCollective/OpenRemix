#include "forward/shadows/settled.h"

namespace remix::forward::shadows {
  void SettledCasters::begin() {
    ++m_frame;
    // Forget casters long gone (destroyed, or out of the game's view).
    if (m_frame % 64 == 0)
      std::erase_if(m_entries, [&](const auto &entry) {
        return !entry.second.settled && m_frame - entry.second.seen > forgetFrames;
      });
    m_commit = m_ready > 0 && m_frame - m_lastCommit >= commitInterval;
    if (m_commit) m_lastCommit = m_frame;
    m_ready = m_count = 0;
    m_changed = false;
  }
  bool SettledCasters::classify(uint64_t key, uint64_t signature) {
    auto [found, inserted] = m_entries.try_emplace(key);
    auto &entry = found->second;
    const bool repeated = !inserted && entry.seen == m_frame;
    if (inserted || entry.signature != signature) {
      // A second draw under one key with another signature is not one caster
      // at rest either.
      if (entry.settled) m_changed = true;
      entry = {signature, m_frame, 0, false};
      return false;
    }
    // A settled caster back in view after frames undrawn is still in the
    // static layers: redrawn() unsettles it if they were redrawn meanwhile.
    entry.seen = m_frame;
    if (!repeated && entry.stable < settleFrames) ++entry.stable;
    if (!entry.settled && entry.stable >= settleFrames) {
      if (m_commit) {
        entry.settled = true;
        m_changed = true;
      } else if (!repeated) {
        ++m_ready;
      }
    }
    if (entry.settled && !repeated) ++m_count;
    return entry.settled;
  }
  void SettledCasters::redrawn() {
    for (auto &[key, entry] : m_entries)
      if (entry.settled && entry.seen != m_frame) {
        entry.settled = false;
        entry.stable = settleFrames; // ready again when it returns
      }
  }
  void SettledCasters::reset() {
    m_entries.clear();
    m_ready = m_count = 0;
    m_commit = m_changed = false;
  }
} // namespace remix::forward::shadows
