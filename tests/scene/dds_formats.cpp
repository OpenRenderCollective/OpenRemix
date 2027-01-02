#include "scene/images.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

// A DDS of single 8-bit values reads as grey, whole with its mips and as a preview.
int main() {
  constexpr size_t header = 148, texels = 4 * 2 + 2 * 1 + 1;
  std::vector<uint8_t> file(header + texels);
  const auto set = [&](size_t at, uint32_t value) { std::memcpy(file.data() + at, &value, 4); };
  set(0, 0x20534444); // "DDS "
  set(4, 124);
  set(12, 2); // height
  set(16, 4); // width
  set(28, 3); // mip levels
  set(76, 32);
  set(80, 4);
  set(84, 0x30315844); // "DX10"
  set(128, 61);        // DXGI_FORMAT_R8_UNORM
  set(132, 3);
  set(140, 1);
  for (size_t i = 0; i < texels; ++i)
    file[header + i] = uint8_t(i * 20);
  const auto path = std::filesystem::temp_directory_path() / "remix-dds-formats-test.dds";
  const auto write = [&](size_t bytes) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(file.data()), std::streamsize(bytes));
  };
  write(file.size());
  bool good = true;
  for (const auto &pixels : {remix::scene::loadTexture(path), remix::scene::loadTexturePreview(path, 64)}) {
    good &= pixels.width == 4 && pixels.height == 2 && !pixels.srgb && pixels.mips.size() == 3;
    size_t texel = 0;
    for (const auto &mip : pixels.mips)
      for (size_t i = 0; i < mip.size(); i += 4, ++texel)
        for (size_t c = 0; c < 4; ++c)
          good &= mip[i + c] == (c == 3 ? 255 : texel * 20);
    good &= texel == texels;
  }
  // A file that ends early is refused.
  write(file.size() - 1);
  try {
    remix::scene::loadTexture(path);
    good = false;
  } catch (...) {
  }
  std::filesystem::remove(path);
  std::puts(good ? "One channel reads as grey" : "Wrong texels");
  return good ? 0 : 1;
}
