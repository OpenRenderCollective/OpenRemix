// A mod's cache file: what is written comes back, and a damaged one is left alone.
#include "usd/mod_cache.h"
#include "platform/utf8_path.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>

using namespace remix;
using namespace remix::usd;

namespace {
  void require(bool good, const char *what) {
    if (!good) {
      std::fprintf(stderr, "failed: %s\n", what);
      std::exit(1);
    }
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
    mesh.drawDistance = float(i) * 100;
    mesh.parts.push_back({uint32_t(i) * 1000, key});
    meshes.meshes.push_back(mesh);
  }

  const auto later = std::filesystem::file_time_type::clock::now() + std::chrono::hours(1);
  auto write = prepareModCacheWrite(file, snapshot, meshes, .01, 2, later);
  require(write.has_value(), "it can be written");
  writeModCache(std::move(*write), false);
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
  require(read->meshes.meshes.size() == meshes.meshes.size(), "every instance");
  for (size_t i = 0; i < meshes.meshes.size(); ++i) {
    const auto &a = meshes.meshes[i], &b = read->meshes.meshes[i];
    require(a.id == b.id && std::memcmp(&a.transform, &b.transform, sizeof(a.transform)) == 0 &&
                a.doubleSided == b.doubleSided && *a.alphaState == *b.alphaState && a.bones == b.bones &&
                a.drawDistance == b.drawDistance && b.parts.size() == 1 && b.parts[0].key == key &&
                b.parts[0].flags == a.parts[0].flags,
            "an instance");
  }
  require(read->meshes.meshes[0].alphaState == read->meshes.meshes[2].alphaState, "equal states are held once");
  require(!readModCache(file, 1, 2, progress), "not for other units");

  // Any byte of the tables lost: no cached mod, or one read whole, but never a crash.
  const auto size = std::filesystem::file_size(file);
  for (uint64_t at = 24; at < size; at += 37) {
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
  require(!modFiles(dependencies, std::filesystem::file_time_type::clock::now()), "a file just written is in doubt");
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

  // The layer changed: not used.
  std::ofstream(layer) << "#usda 1.0 other";
  require(!unchanged(*files), "another size");
  require(!readModCache(file, .01, 2, progress), "not after a change");
  std::filesystem::remove(file);
  std::filesystem::remove(layer);
  std::puts("mod cache passed");
}
