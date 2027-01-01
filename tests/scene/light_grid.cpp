#include "scene/light_grid.h"
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#define CHECK(x)                                                                                                       \
  do {                                                                                                                 \
    if (!(x)) {                                                                                                        \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                     \
      std::exit(1);                                                                                                    \
    }                                                                                                                  \
  } while (0)
using namespace remix::scene;

// Every lit leaf is in the whole list and in its cell of each size, once, with
// its share of the list's power; unlit leaves and inner nodes are in none.
static void check(const std::vector<LightNode> &nodes, float units) {
  LightGrid grid;
  std::map<uint32_t, float> lit;
  for (uint32_t i = 0; i < nodes.size(); ++i)
    if (nodes[i].links[3] <= 1 && nodes[i].minimumPower[3] > 0)
      lit[i] = nodes[i].minimumPower[3];
  CHECK(grid.build(nodes, units) == !lit.empty());
  if (lit.empty())
    return;
  const auto &w = grid.words();
  const auto real = [&](size_t i) { return std::bit_cast<float>(w[i]); };
  CHECK(std::has_single_bit(w[0]) && w[2] == lit.size());
  const auto list = [&](uint32_t first, uint32_t count, float power, const auto &each) {
    float before = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t node = w[w[1] + (first + i) * 2];
      const float share = real(w[1] + (first + i) * 2 + 1);
      CHECK(lit.contains(node) && share >= before && share <= 1);
      CHECK(std::abs((share - before) * power - lit[node]) <= 1e-3f * lit[node] + 2e-6f * power);
      before = share;
      each(node);
    }
    CHECK(before == 1);
  };
  std::map<uint32_t, int> seen;
  list(0, w[2], real(3), [&](uint32_t node) { ++seen[node]; });
  for (uint32_t slot = 0; slot < w[0]; ++slot) {
    LightGrid::Cell cell;
    std::memcpy(&cell, &w[LightGrid::headerWords + slot * 8], sizeof(cell));
    if (!cell.key)
      continue;
    CHECK(cell.key == LightGrid::key(cell.x, cell.y, cell.z, cell.level));
    // Found as the shader looks: from its key on, no gap before it.
    bool found = false;
    for (uint32_t p = 0; p < LightGrid::probes && !found; ++p) {
      const uint32_t at = (cell.key + p) & (w[0] - 1);
      CHECK(w[LightGrid::headerWords + at * 8 + 3] != 0);
      found = at == slot;
    }
    CHECK(found);
    const float inverse = real(4 + cell.level * 4);
    list(cell.first, cell.count, cell.power, [&](uint32_t node) {
      const auto &n = nodes[node];
      const int at[3] = {cell.x, cell.y, cell.z};
      for (int c = 0; c < 3; ++c)
        CHECK(int(std::floor(.5f * (n.maximum[c] + n.minimumPower[c]) * inverse)) == at[c]);
      ++seen[node];
    });
  }
  CHECK(seen.size() == lit.size());
  for (const auto &[node, times] : seen)
    CHECK(times == int(LightGrid::levels) + 1);
}
int main() {
  std::mt19937 random(7);
  std::uniform_real_distribution<float> at(-3000, 3000), power(0, 5);
  check({}, 1);
  for (const uint32_t count : {1u, 2u, 129u, 20000u}) {
    std::vector<LightNode> nodes(count);
    for (uint32_t i = 0; i < count; ++i) {
      for (int c = 0; c < 3; ++c) {
        const float p = c == 1 ? at(random) * .01f : at(random);
        nodes[i].minimumPower[c] = p - .1f;
        nodes[i].maximum[c] = p + .1f;
      }
      nodes[i].minimumPower[3] = i % 7 == 3 ? 0 : power(random) + .01f;
      nodes[i].links[3] = i % 11 == 5 ? 4 : 1; // some inner nodes
    }
    check(nodes, 1);
    check(nodes, 39.37f);
    // All in one place: one cell of each size.
    for (auto &n : nodes)
      for (int c = 0; c < 3; ++c)
        n.minimumPower[c] = 5, n.maximum[c] = 5;
    check(nodes, 1);
  }
  std::vector<LightNode> many(400000);
  for (auto &n : many) {
    for (int c = 0; c < 3; ++c)
      n.minimumPower[c] = n.maximum[c] = at(random);
    n.minimumPower[3] = power(random) + .01f;
    n.links[3] = 1;
  }
  LightGrid grid;
  const auto start = std::chrono::steady_clock::now();
  CHECK(grid.build(many, 1));
  std::printf("400000 lights: %.1f ms, %.1f MiB\n",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
              grid.words().size() * 4 / 1048576.);
  std::puts("light grid: ok");
}
