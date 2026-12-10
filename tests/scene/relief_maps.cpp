// The SCCR field registry (scene/relief_maps.h): fields at material
// creation, background cones, the disk cache and the material swap.
#include "scene/fixtures.h"
#include "scene/relief_cones.h"
#include "scene/relief_maps.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

using namespace remix::test;
namespace scene = remix::scene;
namespace relief = remix::scene::relief;

namespace {
  // A square height map: a few bumps, so cones differ from texel to texel.
  std::shared_ptr<scene::Texture> heightMap(uint32_t size, uint64_t hash) {
    auto texture = std::make_shared<scene::Texture>();
    auto &p = texture->pixels;
    p.width = p.height = size;
    p.srgb = false;
    for (uint32_t level = size; level; level /= 2) {
      auto &mip = p.mips.emplace_back(size_t(level) * level * 4, 255);
      for (uint32_t y = 0; y < level; ++y)
        for (uint32_t x = 0; x < level; ++x) {
          const float u = (x + .5f) / level, v = (y + .5f) / level;
          const float h = .5f + .25f * std::sin(u * 12.f) * std::cos(v * 9.f) + .2f * ((x * 7 + y * 3) % 5 == 0);
          mip[(size_t(y) * level + x) * 4] = uint8_t(std::clamp(h, 0.f, 1.f) * 255);
        }
    }
    texture->hash = hash;
    return texture;
  }
  size_t files(const std::filesystem::path &directory) {
    size_t count = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
      count += it->path().extension() == ".cone";
    return count;
  }
  bool sameHeights(const scene::Texture &field, const scene::Texture &source) {
    if (field.pixels.mips.size() != source.pixels.mips.size() || field.pixels.srgb)
      return false;
    for (size_t level = 0; level < source.pixels.mips.size(); ++level)
      for (size_t i = 0; i < source.pixels.mips[level].size(); i += 4)
        if (field.pixels.mips[level][i] != source.pixels.mips[level][i] || field.pixels.mips[level][i + 3] != 255 ||
            (level && field.pixels.mips[level][i + 1]))
          return false;
    return true;
  }
  // The stored cones (G at level 0) are those of the CPU kernel.
  bool fullCones(const scene::Texture &field, const relief::Settings &s) {
    const auto &p = field.pixels;
    relief::DepthField depths{p.width, p.height, {}};
    for (size_t i = 0; i < size_t(p.width) * p.height; ++i)
      depths.depth.push_back(1 - p.mips[0][4 * i] / 255.f);
    const auto params = relief::generationParams(p.width, p.height, s.nearRadius, s.raySteps);
    const auto pyramid = relief::maxPyramid(depths, params.farLevels);
    for (uint32_t y = 0; y < p.height; ++y)
      for (uint32_t x = 0; x < p.width; ++x) {
        const float stored = relief::storedCone(relief::coneRatio(pyramid, params, int(x), int(y)));
        if (std::lround(stored * 255) != p.mips[0][(size_t(y) * p.width + x) * 4 + 1])
          return false;
      }
    return true;
  }

  void registry(const std::filesystem::path &cache) {
    relief::Settings settings;
    settings.cacheDirectory = cache;
    auto source = heightMap(128, 0x51);
    {
      relief::Maps maps;
      maps.configure(settings);
      require(!maps.field(source).texture, "Without displacement there is no field");
      settings.enabled = true;
      maps.configure(settings);
      auto first = maps.field(source);
      require(first.texture && first.texture != source && first.cones && sameHeights(*first.texture, *source),
              "A field copies the height into R of every level");
      require(maps.field(source) == first, "A field is kept for its source");
      auto progress = maps.progress();
      require(progress.maps == 1 && progress.coarse == 1 && progress.pending == 1,
              "A map larger than a tile starts with coarse cones and queues the full ones");
      bool anyCone = false;
      for (size_t i = 0; i < 128 * 128; ++i)
        anyCone |= first.texture->pixels.mips[0][4 * i + 1] != 0;
      require(anyCone, "Coarse cones are there at once");
      maps.wait();
      require(maps.collect(), "Finished cones are published");
      auto second = maps.field(source);
      require(second.texture != first.texture && second.cones && sameHeights(*second.texture, *source) &&
                  fullCones(*second.texture, settings),
              "Published cones are the kernel's, as a new texture");
      require(maps.progress().full == 1 && maps.progress().pending == 0 && !maps.conservative(), "The map is complete");
      require(files(cache) == 1, "Generated cones are written to the disk cache");
    }
    {
      relief::Maps maps;
      maps.configure(settings);
      auto field = maps.field(source);
      require(field.cones && maps.progress().full == 1 && maps.progress().pending == 0 &&
                  fullCones(*field.texture, settings),
              "A disk-cache hit gives the full cones at once");
      auto changed = settings;
      changed.raySteps = 0;
      require(maps.configure(changed), "A generation setting re-resolves every field");
      field = maps.field(source);
      require(maps.progress().pending == 1, "Other generation settings are another cache key");
      maps.wait();
      maps.collect();
      require(files(cache) == 2 && fullCones(*maps.field(source).texture, changed) && maps.conservative(),
              "Without a ray walk the cones are conservative");
      changed.coarseOnly = true;
      maps.configure(changed);
      require(maps.field(source).cones && maps.progress().coarse == 1 && maps.progress().pending == 0 &&
                  maps.conservative(),
              "Coarse only: coarse cones, no generation");
      changed.coarseOnly = false;
      changed.maxResolution = 64;
      maps.configure(changed);
      require(maps.field(source).texture == source && !maps.field(source).cones,
              "A map over the size limit is sampled as is");
      changed.maxResolution = 4096;
      changed.cones = false;
      maps.configure(changed);
      require(maps.field(source).texture == source && !maps.field(source).cones,
              "Without cone maps the height map is sampled as is");
      changed.cones = true;
      maps.configure(changed);
      changed.cacheDirectory = cache / "other";
      require(!maps.configure(changed), "Disk cache settings keep the fields");
    }
    {
      relief::Maps maps;
      auto quiet = settings;
      quiet.diskCache = false;
      quiet.cacheDirectory = cache / "unused";
      maps.configure(quiet);
      auto small = heightMap(32, 0x52);
      auto field = maps.field(small);
      require(field.cones && maps.progress().full == 1 && fullCones(*field.texture, quiet),
              "A map of one tile gets its full cones at once");
      maps.field(heightMap(128, 0x53));
      maps.wait();
      maps.collect();
      require(!std::filesystem::exists(quiet.cacheDirectory), "Without the disk cache nothing is written");
      require(!maps.collect() && maps.progress().maps == 1, "A map whose source is gone is dropped");
    }
    // Trimming keeps the newest files under the limit.
    relief::trimCache(cache, 0);
    require(files(cache) == 0, "The cache is trimmed to its size limit");
  }

  // Finished cones re-create the materials that use the map.
  void swap(const std::filesystem::path &cache) {
    remix::NativeResources r;
    std::vector<uint8_t> texels(128 * 128 * 4, 255);
    for (size_t i = 0; i < 128 * 128; ++i)
      texels[4 * i] = uint8_t((i * 37 + i / 128 * 11) % 256);
    remixapi_TextureInfo texture{};
    texture.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    texture.hash = 0x60;
    texture.format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
    texture.width = texture.height = 128;
    texture.depth = texture.mipLevels = 1;
    texture.data = texels.data();
    texture.dataSize = texels.size();
    remixapi_TextureHandle th;
    r.createTexture(texture, th);
    const auto path = std::filesystem::path("0x60");
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.heightTexture = path.c_str();
    opaque.displaceIn = .05f;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0x61;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    const auto mesh = quad(r, 0x62, handle);
    r.drawInstance(instance(mesh));
    auto flat = r.draws().back().material;
    require(!flat->reliefField && flat->heightTexture && !scene::displacedMaterial(*flat),
            "While displacement is off the material is flat");
    relief::Settings settings;
    settings.enabled = true;
    settings.cacheDirectory = cache;
    r.setReliefSettings(settings);
    require(flat->retired, "Turning displacement on re-creates the material");
    r.finishFrame();
    r.drawInstance(instance(mesh));
    auto coarse = r.draws().back().material;
    require(coarse != flat && coarse->reliefField && coarse->reliefCones && scene::displacedMaterial(*coarse),
            "The new material samples the field");
    r.reliefMaps().wait();
    r.serviceRelief();
    require(coarse->retired, "Finished cones re-create the material");
    r.finishFrame();
    r.drawInstance(instance(mesh));
    auto full = r.draws().back().material;
    require(full != coarse && full->reliefField != coarse->reliefField && full->reliefCones,
            "Draws see the field with the full cones");
    r.createMaterial(info, handle);
    r.finishFrame();
    r.drawInstance(instance(mesh));
    require(r.draws().back().material == full, "Creating the material again keeps it");
    r.setReliefSettings({});
    r.finishFrame();
    r.drawInstance(instance(mesh));
    require(!r.draws().back().material->reliefField, "Turning displacement off makes it flat again");
  }
} // namespace

int main() {
  const auto cache =
      std::filesystem::temp_directory_path() /
      ("remix-relief-maps-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::remove_all(cache);
  registry(cache);
  swap(cache / "swap");
  std::filesystem::remove_all(cache);
  std::puts("SCCR field registry passed");
  return 0;
}
