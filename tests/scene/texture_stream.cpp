#include "scene/images.h"
#include "scene/texture_stream.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

// Stand-ins of file textures: the same pixels as a direct read whoever read
// them, and the last run's folders read ahead before a material asks.
//   remix-texture-stream-test <scratch folder>
//   remix-texture-stream-test <scratch folder> <folder of .dds>   times real textures

using namespace remix::scene;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
  int failures = 0;
  void expect(bool good, const char *what) {
    if (!good) {
      std::printf("wrong: %s\n", what);
      ++failures;
    }
  }
  double since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  }
  // A BC1 texture of 256x256 with all its levels, its blocks filled by number.
  void write(const fs::path &path, uint32_t number) {
    std::vector<uint8_t> file(128);
    const auto set = [&](size_t at, uint32_t value) { std::memcpy(file.data() + at, &value, 4); };
    set(0, 0x20534444);
    set(4, 124);
    set(12, 256);
    set(16, 256);
    set(28, 9);
    set(76, 32);
    set(80, 4);
    set(84, 0x31545844); // DXT1
    for (uint32_t edge = 256; edge; edge /= 2)
      for (uint32_t block = 0; block < std::max(1u, edge / 4) * std::max(1u, edge / 4); ++block) {
        const uint32_t words[] = {0xffff0000u ^ (number * 0x01010101u), block * 0x9e3779b9u + number + edge};
        const auto *bytes = reinterpret_cast<const uint8_t *>(words);
        file.insert(file.end(), bytes, bytes + 8);
      }
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char *>(file.data()), std::streamsize(file.size()));
  }
  Pixels direct(const fs::path &path) {
    auto pixels = loadTexturePreview(path, TextureStream::standInEdge);
    generateMips(pixels);
    return pixels;
  }
  bool same(const Pixels &a, const Pixels &b) {
    if (a.width != b.width || a.height != b.height || a.srgb != b.srgb || a.mips != b.mips ||
        bool(a.compressed) != bool(b.compressed))
      return false;
    return !a.compressed || (a.compressed->hash == b.compressed->hash && a.compressed->upload == b.compressed->upload);
  }
  bool waitFor(const TextureStream &stream, size_t count) {
    const auto start = Clock::now();
    while (stream.standInsRead() < count && since(start) < 30000)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return stream.standInsRead() >= count;
  }
  std::string text(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }

  // Materials of three textures each, as createMaterial asks for them.
  void time(const std::vector<fs::path> &files, const fs::path &list, const char *name, bool prepared, bool settled) {
    TextureStream stream(list);
    if (settled)
      waitFor(stream, files.size());
    double worst = 0;
    const auto start = Clock::now();
    const size_t count = std::min<size_t>(files.size(), 168); // 56 materials: the first car shown
    // (Spread over the folder, as a car's are.)
    const size_t step = files.size() / count;
    for (size_t i = 0; i + 3 <= count; i += 3) {
      const auto one = Clock::now();
      if (prepared)
        stream.prepare({files[i * step], files[(i + 1) * step], files[(i + 2) * step]});
      for (size_t n = 0; n < 3; ++n)
        (void)stream.standIn(files[(i + n) * step]);
      worst = std::max(worst, since(one));
    }
    std::printf("%-44s %7.1f ms for %zu stand-ins, slowest material %.1f ms\n", name, since(start), count, worst);
  }
} // namespace

int main(int argc, char **argv) {
  if (argc < 2)
    return 2;
  const fs::path root = fs::absolute(argv[1]).lexically_normal();
  if (argc > 2) {
    std::vector<fs::path> files;
    for (const auto &entry : fs::directory_iterator(argv[2]))
      if (entry.path().extension() == ".dds")
        files.push_back(fs::absolute(entry.path()).lexically_normal());
    std::sort(files.begin(), files.end());
    const auto list = root / "timed.txt";
    fs::remove(list);
    {
      const auto start = Clock::now();
      for (size_t i = 0; i < 168; ++i)
        (void)direct(files[i * (files.size() / 168)]);
      std::printf("%-44s %7.1f ms for 168 stand-ins\n", "read one after the other (files now cached)", since(start));
    }
    time(files, {}, "folders not read ahead, one at a time", false, false);
    time(files, list, "first run, a material's side by side, folder", true, false);
    time(files, list, "later run, the folder read at the start", true, true);
    fs::remove(list);
    return 0;
  }
  const auto textures = root / "textures", list = root / "cache" / "texture-folders.txt";
  fs::create_directories(textures);
  std::error_code error;
  fs::remove(list, error);
  std::vector<fs::path> files;
  for (uint32_t i = 0; i < 60; ++i) {
    files.push_back(textures / ("t" + std::to_string(i) + ".dds"));
    write(files.back(), i);
  }
  // Not a texture: the reader passes over it, the one who names it is told.
  const auto broken = textures / "broken.dds";
  std::ofstream(broken) << "nothing";
  {
    TextureStream stream(list);
    for (size_t i = 0; i < files.size(); i += 3) {
      stream.prepare({files[i], files[i + 1], files[i + 2]});
      for (size_t n = i; n < i + 3; ++n)
        expect(same(stream.standIn(files[n]), direct(files[n])), "a stand-in differs from its file");
    }
    bool refused = false;
    try {
      (void)stream.standIn(broken);
    } catch (...) {
      refused = true;
    }
    expect(refused, "a broken file gave a stand-in");
    expect(waitFor(stream, files.size()), "the folder was not read ahead");
    // An upload empties the blocks of the one it was given, not the kept ones.
    auto first = stream.standIn(files[0]);
    expect(bool(first.compressed), "the stand-in of a BC1 file is not compressed");
    if (first.compressed)
      first.compressed->upload.clear();
    expect(same(stream.standIn(files[0]), direct(files[0])), "a kept stand-in changed with its copy");
  }
  const auto folder = textures.u8string();
  expect(text(list) == std::string(folder.begin(), folder.end()) + "\n", "the folder was not written down");
  // A folder that is gone and an empty line do no harm.
  std::ofstream(list, std::ios::app | std::ios::binary) << "\n" << (root / "gone").string() << "\n";
  {
    TextureStream stream(list);
    expect(waitFor(stream, files.size()), "the last run's folder was not read at the start");
    expect(stream.standInsRead() == files.size(), "more stand-ins than textures");
    expect(same(stream.standIn(files[7]), direct(files[7])), "a stand-in read at the start differs");
  }
  {
    // Without a list nothing is read before it is asked for, and nothing of
    // the folder but that.
    TextureStream stream;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    expect(!stream.standInsRead(), "read ahead without a list");
    expect(same(stream.standIn(files[3]), direct(files[3])), "a stand-in without a list differs");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    expect(stream.standInsRead() == 1, "a folder was read ahead without a list");
    // Turned on while it runs: the last run's folder, and the one in use.
    stream.readFolders(list);
    expect(waitFor(stream, files.size()), "turned on later, the folder was not read");
    // And off again: what is there stays, no new folder is read.
    stream.readFolders({});
    const auto other = root / "other";
    fs::create_directories(other);
    write(other / "a.dds", 100);
    write(other / "b.dds", 101);
    (void)stream.standIn(other / "a.dds");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    expect(stream.standInsRead() == files.size() + 1, "a folder was read after it was turned off");
    stream.readFolders(list);
    (void)stream.standIn(other / "a.dds");
    expect(waitFor(stream, files.size() + 2), "turned on again, a folder was not read");
  }
  {
    // Many finished at once come a few at a time, and all of them come.
    TextureStream stream;
    std::vector<std::shared_ptr<Texture>> standIns;
    for (const auto &file : files)
      stream.add(file, standIns.emplace_back(std::make_shared<Texture>()));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    size_t taken = 0, largest = 0;
    for (const auto start = Clock::now(); taken < files.size() && since(start) < 30000;) {
      const auto some = stream.take(1ull << 30);
      largest = std::max(largest, some.size());
      taken += some.size();
      if (some.empty())
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    expect(taken == files.size() && stream.idle(), "a whole texture never came");
    expect(largest == TextureStream::takeAtLeast, "a frame took more or fewer than its share");
  }
  for (int round = 0; round < 50; ++round) // stopped while the readers are busy
    TextureStream(list).prepare({files[0], files[1]});
  std::puts(failures ? "failed" : "stand-ins are the same however they are read");
  return failures ? 1 : 0;
}
