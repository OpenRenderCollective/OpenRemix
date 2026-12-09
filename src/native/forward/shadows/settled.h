#pragma once
#include <cstdint>
#include <unordered_map>

namespace remix::forward::shadows {
  // Dynamic shadow casters that have stopped moving (a physics prop at rest,
  // a closed door). Without this, every caster the bake did not capture is
  // redrawn into the moving sun and local layers each frame. A settled caster
  // is drawn into the cached static layers with the baked world instead.
  //
  // A caster settles after `settleFrames` frames with one signature
  // (transform, pose, geometry). Settling is committed in batches, at most
  // once per `commitInterval` frames, because each commit redraws the static
  // layers. A settled caster that changes leaves the set at once (its old
  // shadow is in the static layers). One that goes undrawn (culled) keeps its
  // place while the static layers still hold it, so turning away and back
  // does not refresh them.
  class SettledCasters {
  public:
    static constexpr uint32_t settleFrames = 60, commitInterval = 30, forgetFrames = 600;
    // Once per frame, before the frame's casters are classified.
    void begin();
    // Whether the caster is drawn with the static layers this frame.
    bool classify(uint64_t key, uint64_t signature);
    // The same answer without recording (a second view of the frame).
    bool settled(uint64_t key, uint64_t signature) const {
      const auto found = m_entries.find(key);
      return found != m_entries.end() && found->second.settled && found->second.signature == signature;
    }
    // After classification: whether the static layers must all be redrawn.
    bool changed() const { return m_changed; }
    // The static layers (any of them) are redrawn this frame from this
    // frame's settled casters. Settled casters not drawn this frame lose
    // their place: those layers no longer hold them.
    void redrawn();
    void reset();
    uint32_t count() const { return m_count; }

  private:
    struct Entry {
      uint64_t signature = 0;
      uint64_t seen = 0;
      uint32_t stable = 0;
      bool settled = false;
    };
    std::unordered_map<uint64_t, Entry> m_entries;
    uint64_t m_frame = 0, m_lastCommit = 0;
    uint32_t m_ready = 0, m_count = 0;
    bool m_commit = false, m_changed = false;
  };
} // namespace remix::forward::shadows
