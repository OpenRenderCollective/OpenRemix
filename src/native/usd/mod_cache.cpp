#include "usd/mod_cache.h"
#include "platform/utf8_path.h"
#include "scene/packages.h"
#include "scene/types.h"
#include "usd/cbor_reader.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>
#include <thread>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace remix::usd {
  namespace {
    // Bump when what a mod's load makes of the same USD changes, or how it is
    // stored: a file from an older build is used as long as this is the same.
    constexpr uint32_t format = 4;
    // The oldest format still read. 3: each mesh with its alphaState in full.
    constexpr uint32_t oldestFormat = 3;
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
    Json identity(double meters, uint32_t axis, uint32_t version = format) {
      Json key = {{"format", version}, {"vertex", sizeof(scene::Vertex)}, {"meters", meters}, {"axis", axis}};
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
      std::vector<std::shared_ptr<const Json>> order; // as they first appeared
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
          else if (name == "alphaState" && in.atNumber())
            mesh.alphaState = order.at(size_t(in.number()));
          else if (name == "alphaState") {
            const auto *begin = in.position();
            in.skip();
            const auto *end = in.position();
            auto &state = states[{reinterpret_cast<const char *>(begin), size_t(end - begin)}];
            if (!state)
              order.push_back(state = std::make_shared<const Json>(Json::from_cbor(begin, end)));
            mesh.alphaState = state;
          } else if (name == "bones")
            mesh.bones = uint32_t(in.number());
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
    template <class A> uint64_t arrayBytes(const A &values) { return values.size() * sizeof(*values.data()); }
    uint64_t geometryBytes(const scene::Surface &surface) {
      return arrayBytes(surface.vertices) + arrayBytes(surface.indices) + arrayBytes(surface.weights) +
             arrayBytes(surface.bones);
    }

    // Says that a file is being read or written, for as long as it lives. On
    // Windows the open file itself says so: it cannot be removed.
    class InUse {
    public:
#ifdef _WIN32
      explicit InUse(const std::filesystem::path &) {}
#else
      explicit InUse(const std::filesystem::path &file) : m_file(::open(file.c_str(), O_RDONLY | O_CLOEXEC)) {
        if (m_file >= 0)
          ::flock(m_file, LOCK_SH);
      }
      ~InUse() {
        if (m_file >= 0)
          ::close(m_file);
      }
      InUse(const InUse &) = delete;
      InUse &operator=(const InUse &) = delete;

    private:
      int m_file;
#endif
    };
    // Removes the file unless it is in use, or was used since `lastUse` was read.
    bool removeUnused(const std::filesystem::path &file, std::filesystem::file_time_type lastUse) {
      std::error_code error;
#ifndef _WIN32
      const int held = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
      if (held < 0)
        return false;
      const bool free = ::flock(held, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK;
#else
      const bool free = true;
#endif
      const bool removed = free && std::filesystem::last_write_time(file, error) == lastUse && !error &&
                           std::filesystem::remove(file, error) && !error;
#ifndef _WIN32
      ::close(held);
#endif
      return removed;
    }

    enum class Condition { Whole, Older, Newer, Damaged, Unreadable };
    // Reads the header and looks whether the file was written whole.
    Condition examine(std::ifstream &in, Header &header) {
      in.seekg(0, std::ios::end);
      if (!in)
        return Condition::Unreadable;
      const uint64_t length = uint64_t(in.tellg());
      if (length < sizeof(header) + sizeof(endMagic))
        return Condition::Damaged;
      in.seekg(0);
      if (!in.read(reinterpret_cast<char *>(&header), sizeof(header)))
        return Condition::Unreadable;
      if (header.magic != magic)
        return Condition::Damaged;
      if (header.format < oldestFormat)
        return Condition::Older;
      if (header.format > format)
        return Condition::Newer;
      const uint64_t body = length - sizeof(header) - sizeof(endMagic);
      if (header.tables > body || header.blob != body - header.tables)
        return Condition::Damaged;
      // The last thing written: a file ending in it was written whole.
      uint32_t end = 0;
      in.seekg(std::streamoff(length - sizeof(end)));
      if (!in.read(reinterpret_cast<char *>(&end), sizeof(end)))
        return Condition::Unreadable;
      return end == endMagic ? Condition::Whole : Condition::Damaged;
    }
    std::string gigabytes(uint64_t bytes) {
      char text[32];
      std::snprintf(text, sizeof(text), "%.2f GB", double(bytes) / 1e9);
      return text;
    }
    std::string files(size_t count) { return std::to_string(count) + (count == 1 ? " file" : " files"); }
    // A name no other write has, in this program or another.
    std::filesystem::path temporaryName(const std::filesystem::path &file) {
      static std::atomic<uint32_t> count{0};
#ifdef _WIN32
      const auto process = uint64_t(GetCurrentProcessId());
#else
      const auto process = uint64_t(::getpid());
#endif
      // (Two games in Proton prefixes of their own can have the same process number.)
      const auto moment = uint64_t(std::chrono::system_clock::now().time_since_epoch().count());
      auto name = file;
      name += "." + std::to_string(process) + "-" + std::to_string(moment) + "-" + std::to_string(count++) + ".tmp";
      return name;
    }
    // A write adds to its file all the time: one untouched for this long was left
    // by a crash.
    constexpr auto abandoned = std::chrono::minutes(10);
  } // namespace

  std::filesystem::path modCacheFolder() {
    const char *setting = std::getenv("OPENREMIX_USD_CACHE");
    if (setting && std::strcmp(setting, "0") == 0)
      return {};
    std::error_code error;
    const auto working = std::filesystem::current_path(error);
    const char *directory = std::getenv("REMIX_CONFIG_DIR");
    const auto config =
        directory && *directory ? utf8Path(directory) : (error ? std::filesystem::path(".") : working) / "openremix";
    return config / "cache" / "usd";
  }

  std::filesystem::path modCacheFile(const std::string &modPath) {
    const auto folder = modCacheFolder();
    if (folder.empty())
      return {};
    auto name = scene::hashBytes(modPath.data(), modPath.size());
    if (const auto content = rootContent(utf8Path(modPath)))
      name = scene::hashBytes(&*content, sizeof(*content), name);
    return folder / (std::to_string(name) + ".bin");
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
      const InUse reading(file);
      std::ifstream in(file, std::ios::binary);
      Header header{};
      if (!in || examine(in, header) != Condition::Whole)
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
      if (tables.at("identity") != identity(meters, axis, header.format))
        return std::nullopt;
      CachedMod mod;
      for (const auto &entry : tables.at("stamps")) {
        const auto path = entry.at(0).get<std::string>();
        if (dependencyStamp(utf8Path(path)) != entry.at(1))
          return std::nullopt;
        mod.snapshot.dependencies.insert(path);
      }
      // Used now, before the long part: no other game picks it as the one unused
      // the longest meanwhile. (Where it may not be written, it just looks older.)
      std::error_code error;
      std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now(), error);
      mod.snapshot.scene = std::move(tables.at("scene"));
      const uint64_t blobStart = sizeof(header) + header.tables;
      struct Job {
        std::shared_ptr<scene::Surface> surface;
        uint64_t offset;
      };
      std::vector<Job> jobs;
      // What the file holds once is read once, for all who use it.
      std::unordered_map<uint64_t, std::shared_ptr<scene::Surface>> places;
      std::vector<std::pair<std::shared_ptr<scene::Surface>, std::shared_ptr<scene::Surface>>> copies; // of the second
      for (const auto &part : tables.at("parts")) {
        std::vector<std::shared_ptr<scene::Surface>> surfaces;
        std::vector<std::string> materials;
        for (const auto &source : part.at("surfaces")) {
          auto surface = std::make_shared<scene::Surface>();
          const size_t counts[] = {source.at("vertices").get<size_t>(), source.at("indices").get<size_t>(),
                                   source.at("weights").get<size_t>(), source.at("bones").get<size_t>()};
          surface->bonesPerVertex = source.at("bonesPerVertex").get<uint32_t>();
          surface->center = source.at("center").get<std::array<float, 3>>();
          const auto offset = source.at("offset").get<uint64_t>();
          uint64_t room = offset > header.blob ? 0 : header.blob - offset;
          const uint64_t sizes[] = {sizeof(scene::Vertex), sizeof(uint32_t), sizeof(float), sizeof(uint32_t)};
          for (int i = 0; i < 4; ++i) {
            if (offset > header.blob || counts[i] > room / sizes[i])
              return std::nullopt;
            room -= counts[i] * sizes[i];
          }
          const auto &first = places.try_emplace(offset, surface).first->second;
          if (first != surface && first->vertices.size() == counts[0] && first->indices.size() == counts[1] &&
              first->weights.size() == counts[2] && first->bones.size() == counts[3])
            copies.emplace_back(surface, first);
          else {
            surface->vertices.resize(counts[0]);
            surface->indices.resize(counts[1]);
            surface->weights.resize(counts[2]);
            surface->bones.resize(counts[3]);
            jobs.push_back({surface, offset});
          }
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
                   bool(blob.read(reinterpret_cast<char *>(values.edit().data()), std::streamsize(arrayBytes(values))));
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
      for (const auto &[surface, first] : copies)
        scene::shareGeometry(*surface, *first);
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
        const std::pair<const char *, uint64_t> counts[] = {{"vertices", surface->vertices.size()},
                                                            {"indices", surface->indices.size()},
                                                            {"weights", surface->weights.size()},
                                                            {"bones", surface->bones.size()},
                                                            {"bonesPerVertex", surface->bonesPerVertex}};
        for (const auto &[name, count] : counts) {
          to.text(name);
          to.number(count);
        }
        // Eight bytes, which writeModCache fills in.
        to.text("offset");
        write.tables.push_back(0x1b);
        write.offsets.push_back(write.tables.size());
        write.tables.insert(write.tables.end(), 8, 0);
        to.text("center");
        to.array(3);
        for (const float value : surface->center)
          to.real(value);
        write.bytes += geometryBytes(*surface);
        write.surfaces.push_back(surface);
      }
    }
    to.text("meshes");
    to.array(meshes.meshes.size());
    // Each state in full where it first appears, then its number: a million
    // instances have a handful, and it was most of what the file says of each.
    std::unordered_map<const Json *, uint64_t> known;
    std::unordered_map<std::string, uint64_t> states;
    for (const auto &mesh : meshes.meshes) {
      to.map(6);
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
      if (const auto it = known.find(mesh.alphaState.get()); it != known.end())
        to.number(it->second);
      else {
        std::vector<uint8_t> bytes;
        Cbor{bytes}.json(*mesh.alphaState);
        const auto [state, added] = states.emplace(std::string(bytes.begin(), bytes.end()), states.size());
        known.emplace(mesh.alphaState.get(), state->second);
        if (added)
          write.tables.insert(write.tables.end(), bytes.begin(), bytes.end());
        else
          to.number(state->second);
      }
      to.text("bones");
      to.number(mesh.bones);
      to.text("parts");
      to.array(mesh.parts.size());
      for (const auto &part : mesh.parts) {
        to.array(2);
        to.number(part.key);
        to.number(part.flags);
      }
    }
    return write;
  }

  std::string writeModCache(ModCacheWrite write, const std::atomic<bool> &cancel, const std::atomic<uint64_t> &limit) {
    // Surfaces that are the same go in once: a mod's trees under every mesh they
    // replace, each with a material of its own, were half of one file. Here,
    // where no load waits for the comparison.
    std::vector<const scene::Surface *> once;
    uint64_t blob = 0;
    {
      std::unordered_multimap<uint64_t, std::pair<const scene::Surface *, uint64_t>> seen;
      for (size_t i = 0; i < write.surfaces.size() && !cancel; ++i) {
        const auto &surface = *write.surfaces[i];
        // A few vertices tell most apart; the rest is compared.
        const uint64_t counts[] = {surface.vertices.size(), surface.indices.size(), surface.weights.size(),
                                   surface.bones.size()};
        const auto key = scene::hashBytes(surface.vertices.data(),
                                          std::min<size_t>(surface.vertices.size(), 16) * sizeof(scene::Vertex),
                                          scene::hashBytes(counts, sizeof(counts)));
        uint64_t offset = blob;
        const auto [from, to] = seen.equal_range(key);
        const auto same =
            std::find_if(from, to, [&](const auto &s) { return scene::sameGeometry(*s.second.first, surface); });
        if (same != to)
          offset = same->second.second;
        else {
          seen.emplace(key, std::pair{&surface, offset});
          once.push_back(&surface);
          blob += geometryBytes(surface);
        }
        for (int byte = 0; byte < 8; ++byte)
          write.tables[write.offsets[i] + byte] = uint8_t(offset >> (56 - 8 * byte));
      }
    }
    if (cancel)
      return {};
    const uint64_t size = sizeof(Header) + write.tables.size() + blob + sizeof(endMagic);
    if (size > limit)
      return limit ? "a prepared mod of " + gigabytes(size) + " is not kept: over the limit of " + gigabytes(limit)
                   : std::string();
    const auto temporary = temporaryName(write.file);
    std::error_code error;
    try {
      std::filesystem::create_directories(write.file.parent_path(), error);
      const auto space = std::filesystem::space(write.file.parent_path(), error);
      if (error || space.available < size + spareDisk)
        return {};
      bool good = false;
      {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        const InUse writing(temporary);
        const Header header{magic, format, write.tables.size(), blob};
        out.write(reinterpret_cast<const char *>(&header), sizeof(header));
        out.write(reinterpret_cast<const char *>(write.tables.data()), std::streamsize(write.tables.size()));
        const auto put = [&](const auto &values) {
          if (!values.empty())
            out.write(reinterpret_cast<const char *>(values.data()), std::streamsize(arrayBytes(values)));
        };
        for (const auto *surface : once) {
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
      if (!good || error) {
        std::filesystem::remove(temporary, error);
        return {};
      }
      // Only now that it is in place: a write that fails costs no other file.
      return trimModCache(write.file.parent_path(), limit, write.file);
    } catch (...) {
      std::filesystem::remove(temporary, error);
    }
    return {};
  }

  std::string trimModCache(const std::filesystem::path &folder, uint64_t limit, const std::filesystem::path &keep) {
    struct File {
      std::filesystem::path path;
      std::filesystem::file_time_type lastUse;
      uint64_t size;
    };
    struct Removed {
      size_t count = 0;
      uint64_t bytes = 0;
      void add(const File &file) { ++count, bytes += file.size; }
    } unused, damaged, older, leftover;
    std::vector<File> kept;
    uint64_t total = 0;
    try {
      std::error_code error;
      const auto now = std::filesystem::file_time_type::clock::now();
      for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code fileError;
        File file{it->path(), {}, 0};
        // Only what this cache writes: <number>.bin and <number>.bin.<more>.tmp.
        const auto name = file.path.filename().string();
        const auto digits = name.find_first_not_of("0123456789");
        if (digits == 0 || digits == std::string::npos || !it->is_regular_file(fileError))
          continue;
        file.lastUse = std::filesystem::last_write_time(file.path, fileError);
        if (!fileError)
          file.size = std::filesystem::file_size(file.path, fileError);
        if (fileError)
          continue; // gone meanwhile
        const std::string_view rest = std::string_view(name).substr(digits);
        if (rest.starts_with(".bin") && rest.ends_with(".tmp")) {
          if (now - file.lastUse > abandoned && removeUnused(file.path, file.lastUse))
            leftover.add(file);
          continue;
        }
        if (rest != ".bin")
          continue;
        if (file.path.filename() != keep.filename()) {
          Header header{};
          auto condition = Condition::Unreadable;
          if (std::ifstream in(file.path, std::ios::binary); in)
            condition = examine(in, header);
          if ((condition == Condition::Damaged || condition == Condition::Older) &&
              removeUnused(file.path, file.lastUse)) {
            (condition == Condition::Older ? older : damaged).add(file);
            continue;
          }
          kept.push_back(file);
        }
        total += file.size;
      }
    } catch (...) {
      // (A folder that cannot be gone through: what was seen of it counts.)
    }
    std::sort(kept.begin(), kept.end(), [](const File &a, const File &b) { return a.lastUse < b.lastUse; });
    for (const auto &file : kept) {
      if (total <= limit)
        break;
      if (removeUnused(file.path, file.lastUse)) {
        unused.add(file);
        total -= file.size;
      }
    }
    std::string text;
    const auto say = [&](const Removed &removed, const std::string &why) {
      if (removed.count)
        text += (text.empty() ? "removed " : ", ") + files(removed.count) + " with " + gigabytes(removed.bytes) + " (" +
                why + ")";
    };
    say(unused, "unused the longest, over the limit of " + gigabytes(limit));
    say(damaged, "damaged");
    say(older, "from an older version");
    say(leftover, "left by a write that never finished");
    if (!text.empty())
      text += "; " + gigabytes(total) + " stay";
    return text;
  }
} // namespace remix::usd
