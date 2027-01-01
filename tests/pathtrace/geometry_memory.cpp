// The traced meshes' vertex and index formats (vertex_packing.h) with their error
// bounds, and the batches their structure builds share scratch memory in.
#include "pathtrace/geometry_memory.h"
#include "pathtrace/vertex_packing.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>

namespace {
  void require(bool value, const char *what) {
    if (!value)
      throw std::runtime_error(what);
  }

  using namespace remix::trace::detail;

  double angle(const float *a, const float *b) {
    // From the cross product: acos of a dot near 1 has no such digits.
    const double x = double(a[1]) * b[2] - double(a[2]) * b[1], y = double(a[2]) * b[0] - double(a[0]) * b[2],
                 z = double(a[0]) * b[1] - double(a[1]) * b[0];
    return std::atan2(std::sqrt(x * x + y * y + z * z),
                      double(a[0]) * b[0] + double(a[1]) * b[1] + double(a[2]) * b[2]);
  }

  void normals() {
    double worst = 0;
    const auto check = [&](float x, float y, float z) {
      const double length = std::sqrt(double(x) * x + double(y) * y + double(z) * z);
      const float n[3] = {float(x / length), float(y / length), float(z / length)};
      float back[3];
      const uint32_t bits = packNormal(n);
      require(bits != noNormal, "A normal packed as none");
      unpackNormal(bits, back);
      require(std::abs(std::hypot(double(back[0]), double(back[1]), double(back[2])) - 1) < 1e-6, "Unit length");
      worst = std::max(worst, angle(n, back));
      // Packing what was unpacked changes nothing: a skinned mesh at rest looks
      // as it does unskinned.
      float again[3];
      unpackNormal(packNormal(back), again);
      require(angle(back, again) < 1e-6, "Packing twice");
    };
    std::mt19937 random(1);
    std::normal_distribution<float> any;
    for (int i = 0; i < 2000000; ++i)
      check(any(random), any(random), any(random));
    // Where the octahedron folds and its corners, from both sides.
    for (const float tiny : {0.f, 1e-7f, -1e-7f, 1e-4f, -1e-4f})
      for (int i = 0; i < 3600; ++i) {
        const float a = float(i) * 3.14159265f / 1800;
        check(std::cos(a), std::sin(a), tiny);
        check(std::cos(a), tiny, std::sin(a));
        check(tiny, std::cos(a), std::sin(a));
      }
    std::printf("normals: at most %.3g radians off (bound %.3g)\n", worst, double(normalError));
    require(worst < normalError, "Normals within their bound");
    // The axes are exact: flat floors and walls shade as before.
    for (int axis = 0; axis < 3; ++axis)
      for (const float sign : {1.f, -1.f}) {
        float n[3] = {}, back[3];
        n[axis] = sign;
        unpackNormal(packNormal(n), back);
        require(std::equal(n, n + 3, back), "An axis changed");
      }
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float none[][3] = {{0, 0, 0}, {nan, 0, 1}, {0, inf, 0}, {0, 0, -inf}, {1e-20f, 0, 0}};
    for (const auto &n : none) {
      float back[3] = {1, 1, 1};
      require(packNormal(n) == noNormal, "No normal");
      unpackNormal(packNormal(n), back);
      require(!back[0] && !back[1] && !back[2], "No normal stays none");
    }
  }

  void colors() {
    // Every value a game can submit comes back; others are cut to 0..1.
    for (unsigned i = 0; i < 256; ++i) {
      const float c[4] = {float(i) / 255, float(255 - i) / 255, float(i) / 255.f, 1};
      const uint32_t packed = packColor(c);
      require((packed & 255) == i && (packed >> 8 & 255) == 255 - i && packed >> 24 == 255, "An 8-bit colour changed");
    }
    const float odd[4] = {-1, 2, std::numeric_limits<float>::quiet_NaN(), .5f};
    require(packColor(odd) == (0x80u << 24 | 0xff00u), "Colours outside 0..1");
  }

  // Random meshes through both widths, as convertMesh writes them.
  void indices() {
    require(narrowIndices(0) && narrowIndices(65535) && !narrowIndices(65536), "Where 16 bits end");
    std::mt19937 random(2);
    for (const size_t vertices : {1, 3, 255, 65534, 65535, 65536, 65537, 1000000}) {
      std::string content(4 * (random() % 5), 'x'); // lists start at multiples of four
      std::vector<std::vector<uint32_t>> lists;
      std::vector<uint64_t> at;
      const bool narrow = narrowIndices(vertices);
      for (int l = 0; l < 6; ++l) {
        auto &list = lists.emplace_back(3 * (random() % 300) + 3 * (l == 0));
        for (auto &index : list)
          index = uint32_t(random() % vertices);
        if (!list.empty())
          list.back() = uint32_t(vertices - 1);
        IndexList out(content, narrow);
        for (size_t i = 0; i < list.size(); i += 3)
          out.add(list.data() + i, 3);
        at.push_back(out.finish());
        require(content.size() % 4 == 0 && listOffset(at.back()) % 4 == 0 && listNarrow(at.back()) == narrow,
                "Lists start at multiples of four");
      }
      for (size_t l = 0; l < lists.size(); ++l)
        for (size_t i = 0; i < lists[l].size(); ++i)
          require(listEntry(content, at[l], i) == lists[l][i], "An index changed");
    }
  }

  void scratch() {
    std::mt19937 random(3);
    for (int run = 0; run < 200; ++run) {
      std::vector<uint64_t> sizes(1 + random() % 50);
      for (auto &size : sizes)
        size = 256 * (1 + random() % (random() % 20 ? 50 : 2000));
      const uint64_t limit = 256 * 300, biggest = *std::max_element(sizes.begin(), sizes.end());
      const auto [batches, most] = remix::trace::scratchBatches(sizes, limit);
      require(batches.size() == sizes.size() && batches[0].offset == 0, "A place for each build");
      require(most <= std::max(limit, biggest), "Scratch beyond its limit");
      uint64_t end = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        require(batches[i].offset == 0 || batches[i].offset == end, "Builds of one batch side by side");
        end = batches[i].offset + sizes[i];
        require(end <= most, "A build past the buffer");
      }
    }
  }
} // namespace

int main() {
  try {
    normals();
    colors();
    indices();
    scratch();
  } catch (const std::exception &error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
