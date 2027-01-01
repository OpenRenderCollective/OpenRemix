// A mod's cache file: what is written comes back, and a damaged one is left alone.
#include "usd/mod_cache.h"
#include "platform/utf8_path.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <fstream>
#include <iterator>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

using namespace remix;
using namespace remix::usd;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
  }
  using namespace std::chrono_literals;
  const std::atomic<bool> running{false};
  const std::atomic<uint64_t> unlimited{UINT64_MAX};
  std::string bytesOf(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
  void age(const std::filesystem::path &file, std::chrono::minutes by) {
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - by);
  }

  // What goes when the files together are over the limit. `source`: a whole file.
  void limits(const std::filesystem::path &folder, const std::filesystem::path &source,
              const std::function<bool(const std::filesystem::path &)> &read) {
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const auto size = std::filesystem::file_size(source);
    const auto a = folder / "1.bin", b = folder / "2.bin", c = folder / "3.bin", d = folder / "4.bin";
    const auto refill = [&] {
      int minutes = 40;
      for (const auto &file : {a, b, c, d}) {
        std::filesystem::copy_file(source, file, std::filesystem::copy_options::overwrite_existing);
        age(file, std::chrono::minutes(minutes -= 5)); // a the oldest
      }
    };
    const auto there = [&](bool first, bool second, bool third, bool fourth) {
      return std::filesystem::exists(a) == first && std::filesystem::exists(b) == second &&
             std::filesystem::exists(c) == third && std::filesystem::exists(d) == fourth;
    };
    refill();
    require(trimModCache(folder, 4 * size).empty() && there(1, 1, 1, 1), "at the limit all stay");
    const auto line = trimModCache(folder, 4 * size - 1);
    require(there(0, 1, 1, 1) && line.find("1 file ") != line.npos && line.find("unused the longest") != line.npos,
            "one byte over: the oldest goes, with a line");
    require(!trimModCache(folder, 2 * size).empty() && there(0, 0, 1, 1), "then the next");
    refill();
    require(read(a), "the oldest is read");
    trimModCache(folder, 2 * size);
    require(there(1, 0, 0, 1), "reading makes it the newest");
    refill();
    trimModCache(folder, size, a);
    require(there(1, 0, 0, 0), "the one just written stays, however old");
    trimModCache(folder, 0);
    require(there(0, 0, 0, 0), "a limit of 0 keeps none");
    require(trimModCache(folder / "absent", 0).empty(), "no folder");

    // Being read: as readModCache holds it. The next one goes in its place.
    refill();
    {
#ifdef _WIN32
      std::ifstream held(a, std::ios::binary);
      require(bool(held), "held");
#else
      const int held = ::open(a.c_str(), O_RDONLY);
      require(held >= 0 && ::flock(held, LOCK_SH) == 0, "held");
#endif
      trimModCache(folder, 3 * size);
      require(there(1, 0, 1, 1), "a file in use stays");
      std::ofstream(a, std::ios::binary | std::ios::in).put('x');
      age(a, 35min);
      require(trimModCache(folder, unlimited).empty() && there(1, 0, 1, 1), "a damaged one in use too");
#ifndef _WIN32
      ::close(held);
#endif
    }
    require(trimModCache(folder, unlimited).find("damaged") != std::string::npos && there(0, 0, 1, 1),
            "and goes once it is free");

    // Damaged ones go first, whatever their age: cut short, or not to its end.
    refill();
    std::filesystem::resize_file(d, size - 1);
    {
      std::fstream tail(c, std::ios::binary | std::ios::in | std::ios::out);
      tail.seekp(std::streamoff(size - 1));
      tail.put(0);
    }
    trimModCache(folder, 2 * size);
    require(there(1, 1, 0, 0), "damaged files go and the good ones stay");
    // A later version's file is not ours to judge; an earlier one's is of no use.
    refill();
    for (const auto &[file, version] : {std::pair{b, uint32_t(1000)}, std::pair{c, uint32_t(1)}}) {
      std::fstream head(file, std::ios::binary | std::ios::in | std::ios::out);
      head.seekp(4);
      head.write(reinterpret_cast<const char *>(&version), sizeof(version));
    }
    require(trimModCache(folder, unlimited).find("older version") != std::string::npos && there(1, 1, 0, 1),
            "of the versions only the old one goes");

    // What a crash left of a write goes, a write under way and other files stay.
    const auto crashed = folder / "7.bin.12-34-0.tmp", old = folder / "8.bin.tmp", writing = folder / "9.bin.5-6-0.tmp",
               other = folder / "notes.bin";
    for (const auto &file : {crashed, old, writing, other})
      std::ofstream(file) << "part";
    for (const auto &file : {crashed, old, other})
      age(file, 30min);
    require(trimModCache(folder, unlimited).find("never finished") != std::string::npos, "leftovers are named");
    require(!std::filesystem::exists(crashed) && !std::filesystem::exists(old) && std::filesystem::exists(writing) &&
                std::filesystem::exists(other),
            "leftovers go");
    std::filesystem::remove_all(folder);
  }
  // Two games in one folder: writing the same file, reading and trimming at once.
  void together(const std::filesystem::path &folder, const std::function<ModCacheWrite(const std::string &)> &prepare,
                const std::function<bool(const std::filesystem::path &)> &read) {
    std::filesystem::remove_all(folder);
    std::atomic<uint64_t> limit{UINT64_MAX};
    writeModCache(prepare("1.bin"), running, limit);
    const auto size = std::filesystem::file_size(folder / "1.bin");
    limit = 2 * size;
    std::vector<std::thread> games;
    for (int game = 0; game < 4; ++game)
      games.emplace_back([&, game] {
        for (int i = 0; i < 40; ++i) {
          const auto name = std::to_string(1 + (i + game) % 4) + ".bin";
          if (!read(folder / name))
            writeModCache(prepare(name), running, limit);
          trimModCache(folder, limit);
        }
      });
    for (auto &game : games)
      game.join();
    trimModCache(folder, limit);
    size_t whole = 0;
    for (const auto &entry : std::filesystem::directory_iterator(folder)) {
      require(entry.path().extension() == ".bin" && read(entry.path()), "only whole files are left");
      ++whole;
    }
    require(whole && whole <= 2, "within the limit");
    std::filesystem::remove_all(folder);
  }
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "a folder to write in");
  const auto folder = utf8Path(argv[1]);
  std::filesystem::create_directories(folder);
  const auto layer = folder / "track.usda", file = folder / "cache.bin";
  std::ofstream(layer) << "#usda 1.0";

  Snapshot snapshot;
  snapshot.scene = {{"lights", Json::array({{{"id", "/RootNode/lights/light_1"}, {"intensity", 2.5}}})}};
  snapshot.dependencies = {layer.string()};
  PreparedMeshes meshes;
  auto surface = std::make_shared<scene::Surface>();
  surface->vertices.resize(3);
  surface->indices = {0, 1, 2};
  surface->center = {1, -2, 3.5f};
  const uint64_t key = 0xfedcba9876543210ull;
  meshes.parts[key] = {{surface}, {"wood"}};
  // The same geometry with another material, some that begins alike, and weights.
  auto tree = std::make_shared<scene::Surface>();
  tree->vertices.resize(5000);
  for (size_t i = 0; i < tree->vertices.size(); ++i)
    tree->vertices.edit()[i].position[0] = float(i);
  tree->indices = {0, 1, 4999};
  auto twin = std::make_shared<scene::Surface>(*tree), alike = std::make_shared<scene::Surface>(*tree),
       skinned = std::make_shared<scene::Surface>(*tree);
  twin->center = {7, 8, 9};
  alike->vertices.edit().back().uv[1] = .5f;
  skinned->weights.assign(5000, 1.f);
  skinned->bones.assign(5000, 3);
  skinned->bonesPerVertex = 1;
  const std::vector<std::shared_ptr<scene::Surface>> trees{tree, twin, alike, skinned, alike};
  meshes.parts[1] = {trees, {"a", "b", "c", "d", "e"}};
  meshes.bytes = 1234;
  meshes.failed = {"/RootNode/meshes/mesh_2"};
  const auto opaque = std::make_shared<const Json>(Json{{"alphaTestEnabled", false}});
  const auto cut = std::make_shared<const Json>(Json{{"alphaTestEnabled", true}, {"alphaTestReferenceValue", 200}});
  for (int i = 0; i < 300; ++i) {
    PreparedMesh mesh;
    mesh.id = "/RootNode/meshes/mesh_1/" + std::to_string(i);
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 4; ++c)
        mesh.transform.matrix[r][c] = float(i) * .1f + float(r * 4 + c);
    mesh.doubleSided = i & 1;
    mesh.alphaState = std::make_shared<const Json>(i & 1 ? *cut : *opaque);
    mesh.bones = uint32_t(i);
    mesh.parts.push_back({uint32_t(i) * 1000, key});
    meshes.meshes.push_back(mesh);
  }

  const auto later = std::filesystem::file_time_type::clock::now() + std::chrono::hours(1);
  auto write = prepareModCacheWrite(file, snapshot, meshes, .01, 2, later);
  require(write.has_value(), "it can be written");
  const auto whole = write->bytes;
  require(writeModCache(std::move(*write), running, unlimited).empty(), "nothing to report");
  if (!std::filesystem::exists(file)) {
    std::puts("mod cache skipped: too little free disk");
    return 77;
  }
  Progress progress;
  const auto read = readModCache(file, .01, 2, progress);
  require(read.has_value(), "it reads back");
  require(read->snapshot.scene == snapshot.scene && read->snapshot.dependencies == snapshot.dependencies, "the scene");
  require(read->meshes.failed == meshes.failed && read->meshes.bytes == meshes.bytes, "the load's results");
  const auto &part = read->meshes.parts.at(key);
  require(part.first.size() == 1 && part.first[0]->indices == surface->indices && part.first[0]->vertices.size() == 3 &&
              part.first[0]->center == surface->center && part.second == std::vector<std::string>{"wood"},
          "the geometry");
  const auto &forest = read->meshes.parts.at(1);
  for (size_t i = 0; i < trees.size(); ++i) {
    const auto &a = *trees[i], &b = *forest.first.at(i);
    require(a.vertices.size() == b.vertices.size() &&
                std::memcmp(a.vertices.data(), b.vertices.data(), a.vertices.size() * sizeof(scene::Vertex)) == 0 &&
                a.indices == b.indices && a.weights == b.weights && a.bones == b.bones &&
                a.bonesPerVertex == b.bonesPerVertex && a.center == b.center &&
                forest.second[i] == std::string(1, char('a' + i)),
            "surfaces stored once and shared");
  }
  require(forest.first[1]->vertices.shares(forest.first[0]->vertices) &&
              forest.first[1]->indices.shares(forest.first[0]->indices) && forest.first[0]->vertices.users() == 2 &&
              forest.first[4]->vertices.shares(forest.first[2]->vertices) &&
              !forest.first[2]->vertices.shares(forest.first[0]->vertices),
          "and are in memory once");
  require(std::filesystem::file_size(file) < whole - 2 * 5000 * sizeof(scene::Vertex) + 100000,
          "equal surfaces are stored once");
  require(read->meshes.meshes.size() == meshes.meshes.size(), "every instance");
  for (size_t i = 0; i < meshes.meshes.size(); ++i) {
    const auto &a = meshes.meshes[i], &b = read->meshes.meshes[i];
    require(a.id == b.id && std::memcmp(&a.transform, &b.transform, sizeof(a.transform)) == 0 &&
                a.doubleSided == b.doubleSided && *a.alphaState == *b.alphaState && a.bones == b.bones &&
                b.parts.size() == 1 && b.parts[0].key == key && b.parts[0].flags == a.parts[0].flags,
            "an instance");
  }
  require(read->meshes.meshes[0].alphaState == read->meshes.meshes[2].alphaState, "equal states are held once");
  require(!readModCache(file, 1, 2, progress), "not for other units");

  // Any byte of the tables lost: no cached mod, or one read whole, but never a crash.
  const auto size = std::filesystem::file_size(file);
  for (uint64_t at = 24; at < size; at += at < 60000 ? 37 : 9973) {
    std::fstream damage(file, std::ios::binary | std::ios::in | std::ios::out);
    damage.seekg(std::streamoff(at));
    const char was = char(damage.get());
    damage.seekp(std::streamoff(at));
    damage.put(char(0xff));
    damage.close();
    readModCache(file, .01, 2, progress);
    std::fstream repair(file, std::ios::binary | std::ios::in | std::ios::out);
    repair.seekp(std::streamoff(at));
    repair.put(was);
  }
  require(readModCache(file, .01, 2, progress).has_value(), "whole again");

  // A loaded mod is kept while its files are as they were: a small mod.usda by
  // what it says, the rest by time and size, a missing one by its absence.
  const auto root = folder / "mod.usda", absent = folder / "absent.dds";
  std::filesystem::remove(absent);
  std::ofstream(root) << "track a";
  const std::set<std::string> dependencies{layer.string(), root.string(), absent.string()};
  const auto fresh = folder / "fresh.usda";
  std::ofstream(fresh) << "just now";
  require(!modFiles({fresh.string()}, std::filesystem::file_time_type::clock::now()),
          "a file just written is in doubt");
  std::filesystem::remove(fresh);
  const auto files = modFiles(dependencies, later);
  require(files && files->size() == 3 && unchanged(*files), "files as they were");
  std::ofstream(root) << "track a";
  require(unchanged(*files), "the same text written again");
  std::ofstream(root) << "track b";
  require(!unchanged(*files), "another text of the same size");
  std::ofstream(root) << "track a";
  std::ofstream(absent) << "x";
  require(!unchanged(*files), "a missing file that appeared");
  std::filesystem::remove(absent);
  require(unchanged(*files), "and went again");
  std::filesystem::remove(root);

  const auto good = [&](const std::filesystem::path &path) {
    Progress reading;
    return readModCache(path, .01, 2, reading).has_value();
  };
  limits(folder / "limits", file, good);
  together(
      folder / "together",
      [&](const std::string &name) {
        return *prepareModCacheWrite(folder / "together" / name, snapshot, meshes, .01, 2, later);
      },
      good);
  // A file of the version before this one is still read. (It said each state in
  // full: the same as now where no two instances share one.)
  {
    auto few = meshes;
    few.meshes.resize(2);
    const auto previous = folder / "previous.bin";
    writeModCache(*prepareModCacheWrite(previous, snapshot, few, .01, 2, later), running, unlimited);
    auto bytes = bytesOf(previous);
    const auto named = bytes.find("format\x04");
    require(named != bytes.npos && bytes[4] == 4, "this version's number");
    bytes[4] = bytes[named + 6] = 3;
    std::ofstream(previous, std::ios::binary) << bytes;
    require(good(previous), "the version before is read");
    std::filesystem::remove(previous);
  }
  // Over the limit on its own: not written, and what was there stays.
  {
    const auto before = bytesOf(file);
    const std::atomic<uint64_t> little{1000};
    const std::atomic<bool> stopped{true};
    auto large = prepareModCacheWrite(file, snapshot, meshes, .01, 2, later);
    require(writeModCache(*large, running, little).find("not kept") != std::string::npos, "too large is reported");
    require(writeModCache(*large, stopped, unlimited).empty() && bytesOf(file) == before, "and nothing is touched");
    for (const auto &entry : std::filesystem::directory_iterator(folder))
      require(entry.path().extension() != ".tmp", "no temporary file is left");
  }

  // The layer changed: not used.
  std::ofstream(layer) << "#usda 1.0 other";
  require(!unchanged(*files), "another size");
  require(!readModCache(file, .01, 2, progress), "not after a change");
  std::filesystem::remove(file);
  std::filesystem::remove(layer);
  std::puts("mod cache passed");
}
