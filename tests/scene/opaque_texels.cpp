#include "scene/opaque_texels.h"
#include <cstdio>
#include <random>

// Every answer against the texels themselves, for textures of many shapes.
int main() {
  std::mt19937 random(7);
  auto upTo = [&](uint32_t n) { return uint32_t(random() % (n + 1)); };
  uint64_t asked = 0, solids = 0;
  for (int round = 0; round < 1500; ++round) {
    const uint32_t width = 1 + upTo(round % 3 ? 90 : 300), height = 1 + upTo(round % 3 ? 90 : 300);
    std::vector<bool> clear(size_t(width) * height);
    const int spots = int(upTo(6));
    for (int s = 0; s < spots; ++s) {
      const uint32_t x = upTo(width - 1), y = upTo(height - 1), w = upTo(20), h = upTo(20);
      for (uint32_t v = y; v < std::min(height, y + h + 1); ++v)
        for (uint32_t u = x; u < std::min(width, x + w + 1); ++u)
          clear[size_t(v) * width + u] = true;
    }
    std::vector<uint64_t> bits((clear.size() + 63) / 64);
    for (size_t i = 0; i < clear.size(); ++i)
      bits[i >> 6] |= uint64_t(clear[i]) << (i & 63);
    remix::scene::OpaqueTexels texels;
    texels.assign(width, height, bits);
    for (int ask = 0; ask < 120; ++ask) {
      const uint32_t x0 = upTo(width - 1), y0 = upTo(height - 1), x1 = x0 + upTo(width - 1 - x0),
                     y1 = y0 + upTo(height - 1 - y0);
      bool solid = true;
      for (uint32_t y = y0; y <= y1; ++y)
        for (uint32_t x = x0; x <= x1; ++x)
          solid &= !clear[size_t(y) * width + x];
      ++asked;
      solids += solid;
      if (texels.solid(x0, y0, x1, y1) != solid) {
        std::printf("wrong: %ux%u [%u %u %u %u] is %s\n", width, height, x0, y0, x1, y1, solid ? "solid" : "not solid");
        return 1;
      }
    }
  }
  std::printf("%llu rectangles right, %llu of them solid\n", (unsigned long long)asked, (unsigned long long)solids);
  return solids && solids != asked ? 0 : 1;
}
