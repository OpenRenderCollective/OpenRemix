// A surface's lists: copies share their values until one is changed.
#include "scene/shared_array.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using remix::scene::SharedArray;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
} // namespace

int main() {
  SharedArray<uint32_t> none, a{1, 2, 3};
  require(none.empty() && none.begin() == none.end() && none.users() == 0, "nothing");
  const std::vector<uint32_t> &empty = none, &values = a;
  require(empty.empty() && values == std::vector<uint32_t>{1, 2, 3} && values.data() == a.data(), "read as a vector");
  auto b = a;
  require(b.shares(a) && b == a && a.users() == 2, "a copy shares");
  b.edit()[1] = 7;
  require(a[1] == 2 && b[1] == 7 && !b.shares(a) && !(b == a) && a.users() == 1, "a change is only its own");
  const auto *place = b.data();
  b.edit()[2] = 8;
  require(b.data() == place, "and copies once");

  const auto changes = [&](const char *what, auto &&change, std::vector<uint32_t> expected) {
    SharedArray<uint32_t> source{1, 2, 3}, copy = source;
    change(copy);
    const std::vector<uint32_t> &now = copy;
    require(now == expected && copy.size() == expected.size() && copy.data() == now.data(), what);
    require(source == SharedArray<uint32_t>{1, 2, 3} && source.users() == 1, "the other is as it was");
  };
  changes("resize", [](auto &l) { l.resize(5); }, {1, 2, 3, 0, 0});
  changes("push_back of a value of its own", [](auto &l) { l.push_back(l[0]); }, {1, 2, 3, 1});
  changes("insert", [](auto &l) { l.insert(l.begin() + 1, {8, 9}); }, {1, 8, 9, 2, 3});
  changes("insert of its own values", [](auto &l) { l.insert(l.end(), l.begin(), l.end()); }, {1, 2, 3, 1, 2, 3});
  changes("assign", [](auto &l) { l.assign(2, 4); }, {4, 4});
  changes("a new list", [](auto &l) { l = {6}; }, {6});
  changes("clear", [](auto &l) { l.clear(); }, {});

  auto moved = std::move(a);
  require(a.empty() && !a.data() && moved.size() == 3 && moved.users() == 1, "moved");
  auto &itself = moved;
  moved = itself;
  require(moved.size() == 3 && moved[2] == 3, "assigned to itself");
  moved = std::vector<uint32_t>();
  require(moved.empty() && moved.users() == 0, "an empty vector");
  std::puts("shared arrays passed");
}
