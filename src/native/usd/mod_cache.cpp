#include "usd/mod_cache.h"
#include "platform/utf8_path.h"
#include "scene/packages.h"
#include "scene/types.h"
#include "usd/cbor_reader.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace remix::usd {
  namespace {
    // Bump when what a mod's load makes of the same USD changes, or how it is
    // stored: a file from an older build is used as long as this is the same.
    constexpr uint32_t format = 4;
    constexpr uint32_t magic = 0x434d524f; // "ORMC"
    constexpr uint32_t endMagic = 0x444e4543;
    // Keep this much of a disk free: a cache is never worth filling one.
    constexpr uint64_t spareDisk = 10ull << 30;
    struct Header {
      uint32_t magic, format;
      uint64_t tables, blob;
    };
    int64_t stampTime(std::filesystem::file_time_type time) { return int64_t(time.time_since_epoch().count()); }
    // A file's time and size, as far as it exists: an absent dependency appearing
    // changes what loads too.
    Json stamp(const std::filesystem::path &path) {
      std::error_code timeError, sizeError;
      const auto time = std::filesystem::last_write_time(path, timeError);
      const auto size = std::filesystem::file_size(path, sizeError);
      return Json::array({timeError ? int64_t(0) : stampTime(time), sizeError ? uint64_t(0) : uint64_t(size)});
    }
    // A mod's root layer counts by what it says, not by when it was written:
    // games choose a set of layers by rewriting a small mod.usda (one per
    // track, say), and each choice keeps a cache of its own.
    constexpr uint64_t smallRoot = 64 << 10;
    std::optional<uint64_t> rootContent(const std::filesystem::path &path) {
      std::error_code error;
      const auto size = std::filesystem::file_size(path, error);
      if (error || size > smallRoot || !path.filename().string().starts_with("mod.usd"))
        return std::nullopt;
      std::ifstream in(path, std::ios::binary);
      std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (in.bad())
        return std::nullopt;
      return scene::hashBytes(text.data(), text.size());
    }
    Json dependencyStamp(const std::filesystem::path &path) {
      if (const auto content = rootContent(path))
        return Json::array({int64_t(0), *content});
      return stamp(path);
    }
    // (Without a time it is absent or counts by what it says; Linux's file times
    // are below zero.)
    bool writtenAfter(const Json &stamp, int64_t limit) {
      const auto time = stamp[0].get<int64_t>();
      return time && time > limit;
    }
    // What a file depends on besides the mod: not the runtime's own build, which
    // made every new one load each mod from its USD again (minutes, for a large
    // one under a running game). A change to what is stored, or to how a mod is
    // read into it, raises `format`.
    Json identity(double meters, uint32_t axis) {
      Json key = {{"format", format},
                  {"vertex", sizeof(scene::Vertex)},
                  {"meters", meters},
                  {"axis", axis}};
      if (const auto reader = scene::textureReaderKey())
        key["textureReader"] = reader;
      return key;
    }
    // The tables as CBOR, written as they are gone through. Built as a Json
    // tree first, a large mod's took millions of small allocations (minutes
    // under Wine, whose heap has one lock, while every thread of a running game
    // waited for it).
    struct Cbor {
      std::vector<uint8_t> &out;
      void head(uint8_t major, uint64_t n) {
        const int bytes = n < 24 ? 0 : n <= 0xff ? 1 : n <= 0xffff ? 2 : n <= 0xffffffff ? 4 : 8;
        out.push_back(uint8_t(major << 5 | (bytes == 0   ? n
                                            : bytes == 1 ? 24
                                            : bytes == 2 ? 25
                                            : bytes == 4 ? 26
                                                         : 27)));
        for (int i = bytes; i-- > 0;)
          out.push_back(uint8_t(n >> (8 * i)));
      }
      void map(uint64_t n) { head(5, n); }
      void array(uint64_t n) { head(4, n); }
      void number(uint64_t n) { head(0, n); }
      void text(std::string_view value) {
        head(3, value.size());
        out.insert(out.end(), value.begin(), value.end());
      }
      void boolean(bool value) { out.push_back(value ? 0xf5 : 0xf4); }
      void real(float value) {
        const auto bits = std::bit_cast<uint32_t>(value);
        out.push_back(0xfa);
        for (int i = 4; i-- > 0;)
          out.push_back(uint8_t(bits >> (8 * i)));
      }
      void json(const Json &value) { Json::to_cbor(value, nlohmann::detail::output_adapter<uint8_t>(out)); }
    };
    // The table of meshes into `meshes`, whose parts are known. The states that
    // are the same are held once, as a mod's million instances have a handful.
    void readMeshes(CborReader in, PreparedMeshes &meshes) {
      std::unordered_map<std::string_view, std::shared_ptr<const Json>> states;
      const uint64_t count = in.array();
      // (No more than the file can hold: its count is not proven yet.)
      meshes.meshes.reserve(size_t(std::min<uint64_t>(count, 1u << 24)));
      for (uint64_t n = 0; n < count; ++n) {
        PreparedMesh mesh;
        bool transform = false, parts = false;
        for (uint64_t fields = in.map(); fields--;) {
          const auto name = in.text();
          if (name == "id")
            mesh.id = in.text();
          else if (name == "transform") {
            transform = in.array() == 12;
            if (!transform)
              throw std::runtime_error("Invalid mesh transform");
            for (auto &row : mesh.transform.matrix)
              for (float &value : row)
                value = in.real();
          } else if (name == "doubleSided")
            mesh.doubleSided = in.boolean();
          else if (name == "alphaState") {
            const auto *begin = in.position();
            in.skip();
            const auto *end = in.position();
            auto &state = states[{reinterpret_cast<const char *>(begin), size_t(end - begin)}];
            if (!state)
              state = std::make_shared<const Json>(Json::from_cbor(begin, end));
            mesh.alphaState = state;
          } else if (name == "bones")
            mesh.bones = uint32_t(in.number());
          else if (name == "drawDistance")
            mesh.drawDistance = in.real();
          else if (name == "parts") {
            parts = true;
            const uint64_t size = in.array();
            for (uint64_t i = 0; i < size; ++i) {
              if (in.array() != 2)
                throw std::runtime_error("Invalid mesh part");
              PreparedMesh::Part part;
              part.key = in.number();
              part.flags = uint32_t(in.number());
              if (!meshes.parts.contains(part.key))
                throw std::runtime_error("Unknown mesh part");
              mesh.parts.push_back(part);
            }
          } else
            in.skip();
        }
        if (mesh.id.empty() || !transform || !parts || !mesh.alphaState)
          throw std::runtime_error("Incomplete mesh");
        meshes.meshes.push_back(std::move(mesh));
      }
    }
    template <class T> uint64_t arrayBytes(const std::vector<T> &values) { return values.size() * sizeof(T); }
  } // namespace

  std::filesystem::path modCacheFile(const std::string &modPath) {
    const char *setting = std::getenv("OPENREMIX_USD_CACHE");
    if (setting && std::strcmp(setting, "0") == 0)
      return {};
    std::error_code error;
    const auto working = std::filesystem::current_path(error);
    const char *directory = std::getenv("REMIX_CONFIG_DIR");
    const auto config =
        directory && *directory ? utf8Path(directory) : (error ? std::filesystem::path(".") : working) / "openremix";
    auto name = scene::hashBytes(modPath.data(), modPath.size());
    if (const auto content = rootContent(utf8Path(modPath)))
      name = scene::hashBytes(&*content, sizeof(*content), name);
    return config / "cache" / "usd" / (std::to_string(name) + ".bin");
  }

  std::optional<ModFiles> modFiles(const std::set<std::string> &dependencies,
                                   std::filesystem::file_time_type loadStarted) {
    const auto limit = stampTime(loadStarted - std::chrono::seconds(2));
    ModFiles files;
    for (const auto &path : dependencies) {
      const auto current = dependencyStamp(utf8Path(path));
      if (writtenAfter(current, limit))
        return std::nullopt;
      files.emplace(path, std::pair{current[0].get<int64_t>(), current[1].get<uint64_t>()});
    }
    return files;
  }

  bool unchanged(const ModFiles &files) {
    return std::all_of(files.begin(), files.end(), [](const auto &file) {
      const auto current = dependencyStamp(utf8Path(file.first));
      return current[0].template get<int64_t>() == file.second.first &&
             current[1].template get<uint64_t>() == file.second.second;
    });
  }

  std::optional<CachedMod> readModCache(const std::filesystem::path &file, double meters, uint32_t axis,
                                        Progress &progress) {
    if (file.empty())
      return std::nullopt;
    try {
      std::ifstream in(file, std::ios::binary | std::ios::ate);
      if (!in)
        return std::nullopt;
      const uint64_t length = uint64_t(in.tellg());
      Header header{};
      if (length < sizeof(header) + sizeof(endMagic))
        return std::nullopt;
      in.seekg(0);
      if (!in.read(reinterpret_cast<char *>(&header), sizeof(header)) || header.magic != magic ||
          header.format != format || length != sizeof(header) + header.tables + header.blob + sizeof(endMagic))
        return std::nullopt;
      // The last thing written: a file ending in it was written whole.
      uint32_t end = 0;
      in.seekg(std::streamoff(length - sizeof(end)));
      if (!in.read(reinterpret_cast<char *>(&end), sizeof(end)) || end != endMagic)
        return std::nullopt;
      std::vector<uint8_t> bytes(static_cast<size_t>(header.tables));
      in.seekg(sizeof(header));
      if (!in.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(bytes.size())))
        return std::nullopt;
      progress.enter(LoadStage::Cache, 0);
      // All but the meshes, which can be a million, as Json.
      Json tables = Json::object();
      std::optional<CborReader> meshes;
      CborReader reader(bytes.data(), bytes.data() + bytes.size());
      for (uint64_t fields = reader.map(); fields--;) {
        const std::string name(reader.text());
        const auto *begin = reader.position();
        reader.skip();
        if (name == "meshes")
          meshes.emplace(begin, reader.position());
        else
          tables[name] = Json::from_cbor(begin, reader.position());
      }
      if (!meshes)
        return std::nullopt;
      if (tables.at("identity") != identity(meters, axis))
        return std::nullopt;
      CachedMod mod;
      for (const auto &entry : tables.at("stamps")) {
        const auto path = entry.at(0).get<std::string>();
        if (dependencyStamp(utf8Path(path)) != entry.at(1))
          return std::nullopt;
        mod.snapshot.dependencies.insert(path);
      }
      mod.snapshot.scene = std::move(tables.at("scene"));
      const uint64_t blobStart = sizeof(header) + header.tables;
      struct Job {
        std::shared_ptr<scene::Surface> surface;
        uint64_t offset;
      };
      std::vector<Job> jobs;
      for (const auto &part : tables.at("parts")) {
        std::vector<std::shared_ptr<scene::Surface>> surfaces;
        std::vector<std::string> materials;
        for (const auto &source : part.at("surfaces")) {
          auto surface = std::make_shared<scene::Surface>();
          surface->vertices.resize(source.at("vertices").get<size_t>());
          surface->indices.resize(source.at("indices").get<size_t>());
          surface->weights.resize(source.at("weights").get<size_t>());
          surface->bones.resize(source.at("bones").get<size_t>());
          surface->bonesPerVertex = source.at("bonesPerVertex").get<uint32_t>();
          surface->center = source.at("center").get<std::array<float, 3>>();
          const auto offset = source.at("offset").get<uint64_t>();
          if (offset > header.blob || arrayBytes(surface->vertices) + arrayBytes(surface->indices) +
                                              arrayBytes(surface->weights) + arrayBytes(surface->bones) >
                                          header.blob - offset)
            return std::nullopt;
          jobs.push_back({surface, offset});
          surfaces.push_back(std::move(surface));
          materials.push_back(source.at("material").get<std::string>());
        }
        mod.meshes.parts.emplace(part.at("key").get<uint64_t>(), std::pair{std::move(surfaces), std::move(materials)});
      }
      readMeshes(*meshes, mod.meshes);
      std::vector<uint8_t>().swap(bytes);
      // In parallel: geometry is nearly all of the time here.
      progress.enter(LoadStage::Cache, uint32_t(jobs.size()));
      std::atomic<size_t> next{0};
      std::atomic<bool> bad{false};
      const auto work = [&] {
        std::ifstream blob(file, std::ios::binary);
        for (size_t i; !bad && (i = next++) < jobs.size();) {
          auto &surface = *jobs[i].surface;
          const auto read = [&](auto &values) {
            return values.empty() ||
                   bool(blob.read(reinterpret_cast<char *>(values.data()), std::streamsize(arrayBytes(values))));
          };
          blob.seekg(std::streamoff(blobStart + jobs[i].offset));
          bool good = read(surface.vertices) && read(surface.indices) && read(surface.weights) && read(surface.bones);
          // As createMesh checks them: the renderer indexes with these.
          for (const auto index : surface.indices)
            good = good && index < surface.vertices.size();
          for (const auto bone : surface.bones)
            good = good && bone < 256;
          if (!good)
            bad = true;
          ++progress.done;
        }
      };
      const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
      std::vector<std::thread> pool;
      for (unsigned t = 1; t < threads && t < jobs.size(); ++t)
        pool.emplace_back(work);
      work();
      for (auto &thread : pool)
        thread.join();
      if (bad)
        return std::nullopt;
      mod.meshes.failed = tables.at("failed").get<std::set<std::string>>();
      mod.meshes.bytes = tables.at("bytes").get<uint64_t>();
      return mod;
    } catch (...) {
      // Anything unexpected in the file: the mod loads from its USD.
      return std::nullopt;
    }
  }

  std::optional<ModCacheWrite> prepareModCacheWrite(const std::filesystem::path &file, const Snapshot &snapshot,
                                                    const PreparedMeshes &meshes, double meters, uint32_t axis,
                                                    std::filesystem::file_time_type loadStarted) {
    if (file.empty())
      return std::nullopt;
    // A failed archive check can be retried next launch. Don't cache the
    // resulting missing paths, which wouldn't appear among the dependencies.
    if (scene::textureReaderKey() && snapshot.scene.contains("warnings"))
      for (const auto &warning : snapshot.scene["warnings"])
        if (warning.is_string() && warning.get_ref<const std::string &>().starts_with("Unresolved texture "))
          return std::nullopt;
    ModCacheWrite write;
    Cbor to{write.tables};
    // A change in the moments before the load counts too: file times are coarse.
    const auto limit = stampTime(loadStarted - std::chrono::seconds(2));
    to.map(7);
    to.text("identity");
    to.json(identity(meters, axis));
    to.text("stamps");
    to.array(snapshot.dependencies.size());
    for (const auto &path : snapshot.dependencies) {
      const auto current = dependencyStamp(utf8Path(path));
      if (writtenAfter(current, limit))
        return std::nullopt;
      to.array(2);
      to.text(path);
      to.json(current);
    }
    to.text("scene");
    to.json(snapshot.scene);
    to.text("failed");
    to.array(meshes.failed.size());
    for (const auto &id : meshes.failed)
      to.text(id);
    to.text("bytes");
    to.number(meshes.bytes);
    write.file = file;
    uint64_t offset = 0;
    to.text("parts");
    to.array(meshes.parts.size());
    for (const auto &[key, part] : meshes.parts) {
      to.map(2);
      to.text("key");
      to.number(key);
      to.text("surfaces");
      to.array(part.first.size());
      for (size_t i = 0; i < part.first.size(); ++i) {
        const auto &surface = part.first[i];
        to.map(8);
        to.text("material");
        to.text(part.second[i]);
        const std::pair<const char *, uint64_t> counts[] = {
            {"vertices", surface->vertices.size()},      {"indices", surface->indices.size()},
            {"weights", surface->weights.size()},        {"bones", surface->bones.size()},
            {"bonesPerVertex", surface->bonesPerVertex}, {"offset", offset}};
        for (const auto &[name, count] : counts) {
          to.text(name);
          to.number(count);
        }
        to.text("center");
        to.array(3);
        for (const float value : surface->center)
          to.real(value);
        offset += arrayBytes(surface->vertices) + arrayBytes(surface->indices) + arrayBytes(surface->weights) +
                  arrayBytes(surface->bones);
        write.surfaces.push_back(surface);
      }
    }
    to.text("meshes");
    to.array(meshes.meshes.size());
    for (const auto &mesh : meshes.meshes) {
      to.map(7);
      to.text("id");
      to.text(mesh.id);
      to.text("transform");
      to.array(12);
      for (const auto &row : mesh.transform.matrix)
        for (const float value : row)
          to.real(value);
      to.text("doubleSided");
      to.boolean(mesh.doubleSided);
      to.text("alphaState");
      to.json(*mesh.alphaState);
      to.text("bones");
      to.number(mesh.bones);
      to.text("drawDistance");
      to.real(mesh.drawDistance);
      to.text("parts");
      to.array(mesh.parts.size());
      for (const auto &part : mesh.parts) {
        to.array(2);
        to.number(part.key);
        to.number(part.flags);
      }
    }
    write.bytes = offset;
    return write;
  }

  void writeModCache(ModCacheWrite write, const std::atomic<bool> &cancel) {
    auto temporary = write.file;
    temporary += ".tmp";
    std::error_code error;
    try {
      std::filesystem::create_directories(write.file.parent_path(), error);
      const auto space = std::filesystem::space(write.file.parent_path(), error);
      if (error || space.available < write.bytes + write.tables.size() + spareDisk)
        return;
      bool good = false;
      {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        const Header header{magic, format, write.tables.size(), write.bytes};
        out.write(reinterpret_cast<const char *>(&header), sizeof(header));
        out.write(reinterpret_cast<const char *>(write.tables.data()), std::streamsize(write.tables.size()));
        const auto put = [&](const auto &values) {
          if (!values.empty())
            out.write(reinterpret_cast<const char *>(values.data()), std::streamsize(arrayBytes(values)));
        };
        for (const auto &surface : write.surfaces) {
          if (cancel)
            break;
          put(surface->vertices);
          put(surface->indices);
          put(surface->weights);
          put(surface->bones);
        }
        out.write(reinterpret_cast<const char *>(&endMagic), sizeof(endMagic));
        out.flush();
        good = bool(out) && !cancel;
      }
      if (good)
        std::filesystem::rename(temporary, write.file, error);
      if (!good || error)
        std::filesystem::remove(temporary, error);
    } catch (...) {
      std::filesystem::remove(temporary, error);
    }
  }
} // namespace remix::usd
