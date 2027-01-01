#pragma once
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace remix::scene {
  // A list of values that copies share until one of them is changed: a surface's
  // geometry, which a mod uses with many materials. Copying it copies no values,
  // and the last copy to go frees them. Reading is as with a std::vector and
  // costs the same. Changing goes through the functions that say so, and gives
  // this copy values of its own first where others share them; elements are
  // changed through edit(), so that reading never makes a copy unseen.
  template <class T> class SharedArray {
  public:
    using value_type = T;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using reference = const T &;
    using const_reference = const T &;
    using iterator = const T *;
    using const_iterator = const T *;

    SharedArray() = default;
    SharedArray(std::vector<T> values) {
      if (!values.empty())
        m_values = std::make_shared<std::vector<T>>(std::move(values));
      update();
    }
    SharedArray(std::initializer_list<T> values) : SharedArray(std::vector<T>(values)) {}
    SharedArray(const SharedArray &) = default;
    SharedArray &operator=(const SharedArray &) = default;
    SharedArray(SharedArray &&other) noexcept
        : m_values(std::move(other.m_values)), m_data(std::exchange(other.m_data, nullptr)),
          m_size(std::exchange(other.m_size, 0)) {}
    SharedArray &operator=(SharedArray &&other) noexcept {
      SharedArray taken(std::move(other));
      std::swap(m_values, taken.m_values);
      std::swap(m_data, taken.m_data);
      std::swap(m_size, taken.m_size);
      return *this;
    }
    SharedArray &operator=(std::initializer_list<T> values) { return *this = SharedArray(values); }

    size_t size() const { return m_size; }
    bool empty() const { return m_size == 0; }
    const T *data() const { return m_data; }
    const T *begin() const { return m_data; }
    const T *end() const { return m_data + m_size; }
    const T &operator[](size_t i) const { return m_data[i]; }
    const T &at(size_t i) const { return values().at(i); }
    const T &front() const { return m_data[0]; }
    const T &back() const { return m_data[m_size - 1]; }
    operator const std::vector<T> &() const { return values(); }
    // Whether both are the same values in the same place.
    bool shares(const SharedArray &other) const { return m_data == other.m_data && m_size == other.m_size; }
    friend bool operator==(const SharedArray &a, const SharedArray &b) {
      return a.shares(b) || a.values() == b.values();
    }

    // How many lists have these values, this one included (0 for an empty one).
    long users() const { return m_values.use_count(); }

    std::span<T> edit() {
      auto &values = own();
      update();
      return values;
    }
    void resize(size_t size) {
      change([&](auto &values) { values.resize(size); });
    }
    void reserve(size_t size) {
      change([&](auto &values) { values.reserve(size); });
    }
    void assign(size_t size, const T &value) { *this = SharedArray(std::vector<T>(size, value)); }
    template <std::input_iterator I> void assign(I first, I last) { *this = SharedArray(std::vector<T>(first, last)); }
    void push_back(const T &value) {
      change([&, copy = value](auto &values) { values.push_back(copy); });
    }
    void insert(const T *at, std::initializer_list<T> added) { insert(at, added.begin(), added.end()); }
    template <std::input_iterator I> void insert(const T *at, I first, I last) {
      const std::vector<T> added(first, last); // (may be values of this list)
      const auto place = at - m_data;
      change([&](auto &values) { values.insert(values.begin() + place, added.begin(), added.end()); });
    }
    void clear() { *this = SharedArray(); }

  private:
    const std::vector<T> &values() const {
      static const std::vector<T> none;
      return m_values ? *m_values : none;
    }
    std::vector<T> &own() {
      if (!m_values)
        m_values = std::make_shared<std::vector<T>>();
      else if (m_values.use_count() > 1)
        m_values = std::make_shared<std::vector<T>>(*m_values);
      return *m_values;
    }
    template <class F> void change(F &&with) {
      with(own());
      update();
    }
    void update() {
      m_data = m_values ? m_values->data() : nullptr;
      m_size = m_values ? m_values->size() : 0;
    }

    std::shared_ptr<std::vector<T>> m_values;
    // As in *m_values, so that reading needs no second look-up.
    const T *m_data = nullptr;
    size_t m_size = 0;
  };
} // namespace remix::scene
