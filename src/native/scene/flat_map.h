#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace remix::scene {
  // A map from handles or identities (0 is none) to small values, in one block
  // of memory: a camera jump looks tens of thousands of them up in one frame.
  // Handles given out one after another lie beside each other. Entries move
  // when any is put in or taken out. The parts of std::unordered_map that its
  // users need, by the same names.
  template <class Value> class FlatMap {
  public:
    using Entry = std::pair<uint64_t, Value>; // first == 0: free
    Entry *find(uint64_t key) { return const_cast<Entry *>(std::as_const(*this).find(key)); }
    const Entry *find(uint64_t key) const {
      if (!key || m_entries.empty())
        return nullptr;
      const Entry &entry = m_entries[locate(key)];
      return entry.first ? &entry : nullptr;
    }
    static constexpr Entry *end() { return nullptr; }
    bool contains(uint64_t key) const { return find(key) != nullptr; }
    size_t size() const { return m_count; }
    bool empty() const { return !m_count; }
    // (key: not 0.)
    Value &operator[](uint64_t key) {
      if ((m_count + 1) * 2 > m_entries.size())
        grow();
      Entry &entry = m_entries[locate(key)];
      if (!entry.first) {
        entry.first = key;
        ++m_count;
      }
      return entry.second;
    }
    void erase(uint64_t key) {
      if (auto *entry = find(key))
        erase(entry);
    }
    void erase(Entry *entry) {
      // What follows without a gap moves up, unless it is where it belongs.
      const size_t mask = m_entries.size() - 1;
      size_t hole = size_t(entry - m_entries.data());
      for (size_t at = (hole + 1) & mask; m_entries[at].first; at = (at + 1) & mask)
        if (((at - home(m_entries[at].first)) & mask) >= ((at - hole) & mask)) {
          m_entries[hole] = std::move(m_entries[at]);
          hole = at;
        }
      m_entries[hole] = {};
      --m_count;
    }
    void clear() {
      if (m_count)
        std::fill(m_entries.begin(), m_entries.end(), Entry{});
      m_count = 0;
    }
    template <class F> void forEach(F &&f) const {
      for (const auto &entry : m_entries)
        if (entry.first)
          f(entry.first, entry.second);
    }

  private:
    // Eight in a row belong together; the rows are scattered.
    size_t home(uint64_t key) const {
      const uint64_t h = (key >> 3) * 0x9E3779B97F4A7C15ull;
      return size_t((h ^ (h >> 29)) << 3 | (key & 7)) & (m_entries.size() - 1);
    }
    size_t locate(uint64_t key) const {
      const size_t mask = m_entries.size() - 1;
      for (size_t at = home(key);; at = (at + 1) & mask)
        if (m_entries[at].first == key || !m_entries[at].first)
          return at;
    }
    void grow() {
      std::vector<Entry> old(std::max<size_t>(64, m_entries.size() * 2));
      old.swap(m_entries);
      for (auto &entry : old)
        if (entry.first)
          m_entries[locate(entry.first)] = std::move(entry);
    }
    std::vector<Entry> m_entries;
    size_t m_count = 0;
  };
} // namespace remix::scene
