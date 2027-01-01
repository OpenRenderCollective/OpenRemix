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
  // A BC5 field's level as the GPU decodes it: R and G per texel, 0..255.
  struct Decoded {
    uint32_t width = 0, height = 0;
    std::vector<float> r, g;
  };
  void decodeChannel(const uint8_t *block, float values[16]) {
    float palette[8] = {float(block[0]), float(block[1])};
    if (block[0] > block[1]) {
      for (int i = 1; i < 7; ++i)
        palette[1 + i] = (float(7 - i) * palette[0] + float(i) * palette[1]) / 7;
    } else {
      for (int i = 1; i < 5; ++i)
        palette[1 + i] = (float(5 - i) * palette[0] + float(i) * palette[1]) / 5;
      palette[6] = 0;
      palette[7] = 255;
    }
    uint64_t codes = 0;
    for (int i = 0; i < 6; ++i)
      codes |= uint64_t(block[2 + i]) << (8 * i);
    for (int i = 0; i < 16; ++i)
      values[i] = palette[(codes >> (3 * i)) & 7];
  }
  std::vector<Decoded> decode(const scene::Texture &field) {
    std::vector<Decoded> levels;
    const auto &c = *field.pixels.compressed;
    size_t offset = 0;
    for (uint32_t level = 0, w = field.pixels.width, h = field.pixels.height; level < c.levels; ++level) {
      Decoded d{w, h, std::vector<float>(size_t(w) * h), std::vector<float>(size_t(w) * h)};
      for (uint32_t by = 0; by < (h + 3) / 4; ++by)
        for (uint32_t bx = 0; bx < (w + 3) / 4; ++bx, offset += 16) {
          float r[16], g[16];
          decodeChannel(c.upload.data() + offset, r);
          decodeChannel(c.upload.data() + offset + 8, g);
          for (uint32_t y = 0; y < 4 && by * 4 + y < h; ++y)
            for (uint32_t x = 0; x < 4 && bx * 4 + x < w; ++x) {
              d.r[size_t(by * 4 + y) * w + bx * 4 + x] = r[y * 4 + x];
              d.g[size_t(by * 4 + y) * w + bx * 4 + x] = g[y * 4 + x];
            }
        }
      levels.push_back(std::move(d));
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
    return levels;
  }
  // The greatest and least of a 4x4 block's values, for the error an encoded
  // block may have: its eight values are a seventh of that range apart.
  float blockRange(const std::vector<float> &values, uint32_t width, uint32_t height, uint32_t x, uint32_t y) {
    float low = 255, high = 0;
    for (uint32_t by = y / 4 * 4; by < std::min(height, y / 4 * 4 + 4); ++by)
      for (uint32_t bx = x / 4 * 4; bx < std::min(width, x / 4 * 4 + 4); ++bx) {
        low = std::min(low, values[size_t(by) * width + bx]);
        high = std::max(high, values[size_t(by) * width + bx]);
      }
    return high - low;
  }
  // A field of an 8-bit source is BC5: R the source's height on every level,
  // to the nearest of its block's values, G zero under level 0.
  bool sameHeights(const scene::Texture &field, const scene::Texture &source) {
    if (!field.pixels.compressed || field.pixels.compressed->block != 5 || field.pixels.srgb ||
        field.pixels.compressed->levels != source.pixels.mips.size())
      return false;
    const auto levels = decode(field);
    for (size_t level = 0; level < levels.size(); ++level) {
      const auto &d = levels[level];
      std::vector<float> heights(d.r.size());
      for (size_t i = 0; i < heights.size(); ++i)
        heights[i] = source.pixels.mips[level][4 * i];
      for (uint32_t y = 0; y < d.height; ++y)
        for (uint32_t x = 0; x < d.width; ++x) {
          const size_t i = size_t(y) * d.width + x;
          if (std::abs(d.r[i] - heights[i]) > blockRange(heights, d.width, d.height, x, y) / 14 + .51f ||
              (level && d.g[i] != 0))
            return false;
        }
    }
    return true;
  }
  // The stored cones (G at level 0) are those of the CPU kernel for the
  // heights as the field decodes, each the greatest of its block's values
  // that is not above the kernel's: never wider, and narrower by less than a
  // step of its block.
  bool fullCones(const scene::Texture &field, const relief::Settings &s) {
    const auto level = decode(field)[0];
    relief::DepthField depths{level.width, level.height, {}};
    for (const float r : level.r)
      depths.depth.push_back(1 - r / 255.f);
    const auto params = relief::generationParams(level.width, level.height, s.nearRadius, s.raySteps);
    const auto pyramid = relief::maxPyramid(depths, params.farLevels);
    std::vector<float> kernel(level.g.size());
    for (uint32_t y = 0; y < level.height; ++y)
      for (uint32_t x = 0; x < level.width; ++x)
        kernel[size_t(y) * level.width + x] =
            float(std::lround(relief::storedCone(relief::coneRatio(pyramid, params, int(x), int(y))) * 255));
    for (uint32_t y = 0; y < level.height; ++y)
      for (uint32_t x = 0; x < level.width; ++x) {
        const size_t i = size_t(y) * level.width + x;
        if (level.g[i] > kernel[i] + 1e-3f ||
            level.g[i] < kernel[i] - blockRange(kernel, level.width, level.height, x, y) / 7 - 1e-3f)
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
      const auto coarseLevels = decode(*first.texture);
      for (const float g : coarseLevels[0].g)
        anyCone |= g != 0;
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
      auto tile = heightMap(32, 0x52); // (`small` is a macro of the Windows headers)
      auto field = maps.field(tile);
      require(field.cones && maps.progress().full == 1 && fullCones(*field.texture, quiet),
              "A map of one tile gets its full cones at once");
      maps.field(heightMap(128, 0x53));
      maps.wait();
      maps.collect();
      require(!std::filesystem::exists(quiet.cacheDirectory), "Without the disk cache nothing is written");
      require(!maps.collect() && maps.progress().maps == 1, "A map whose source is gone is dropped");
    }
    {
      // A map over immediateTexels: nothing of it is made by the caller.
      relief::Maps maps;
      auto quiet = settings;
      quiet.diskCache = false;
      quiet.coarseOnly = true;
      maps.configure(quiet);
      auto large = heightMap(1024, 0x54);
      auto first = maps.field(large);
      require(first.texture == large && !first.cones && maps.progress().pending == 1,
              "A large map is sampled as it is while its field is made");
      maps.wait();
      require(maps.collect(), "Its field is published when made");
      auto field = maps.field(large);
      require(field.texture != large && field.cones && sameHeights(*field.texture, *large) &&
                  maps.progress().coarse == 1 && maps.progress().pending == 0,
              "A large map's field comes from the background thread");
      bool anyCone = false;
      const auto levels = decode(*field.texture);
      for (const float g : levels[0].g)
        anyCone |= g != 0;
      require(anyCone, "with its cones");
    }
    // Trimming keeps the newest files under the limit.
    relief::trimCache(cache, 0);
    require(files(cache) == 0, "The cache is trimmed to its size limit");
  }

  // Edited height maps (Settings::edges): a field for each depth, its cones
  // those of the edited heights, cached beside the plain map's.
  void edited(const std::filesystem::path &cache) {
    relief::Settings settings;
    settings.enabled = true;
    settings.cacheDirectory = cache;
    auto source = heightMap(128, 0x71);
    relief::Maps maps;
    maps.configure(settings);
    const auto plain = maps.field(source, .05f);
    require(maps.field(source, .1f) == plain, "Without edits a map has one field for every depth");
    maps.wait();
    maps.collect();
    require(files(cache) == 1, "and one file");
    settings.edges.maxAngle = 50;
    settings.edges.inScale = 2;
    require(!maps.configure(settings), "Settings of an edit that is off keep the fields");
    settings.edges.soften = settings.edges.smooth = true;
    settings.edges.outScale = 3;
    require(maps.configure(settings), "An edit re-resolves them");
    require(maps.field(source, .02f, .01f).texture == source && maps.progress().pending == 1,
            "The map is sampled as it is while its edit is made");
    maps.field(source, .25f);
    require(maps.progress().pending == 2, "Each depth has a field of its own");
    maps.wait();
    require(maps.collect(), "Edited fields are published");
    auto thin = maps.field(source, .02f, .01f);
    const auto deep = maps.field(source, .25f);
    require(thin.cones && deep.cones && thin.texture != deep.texture && maps.field(source, .0625f, .125f) == deep,
            "a field goes by the depth its material is drawn with");
    require(files(cache) == 3, "Edited cones have files of their own");
    require(fullCones(*thin.texture, settings) && fullCones(*deep.texture, settings),
            "Cones are the kernel's for the edited heights");
    // The edit starts from the heights as the plain field holds them.
    std::vector<float> heights = decode(*plain.texture)[0].r;
    for (float &h : heights)
      h /= 255;
    const auto before = heights;
    relief::editEdges(heights, 128, 128, relief::edgeParams(settings.edges, .5f, 128, 128),
                      [](size_t count, const std::function<void(size_t)> &body) {
                        for (size_t i = 0; i < count; ++i)
                          body(i);
                      });
    const auto levels = decode(*deep.texture);
    float change = 0;
    for (uint32_t y = 0; y < 128; ++y)
      for (uint32_t x = 0; x < 128; ++x) {
        const size_t i = y * 128 + x;
        change = std::max(change, std::abs(before[i] - heights[i]));
        require(std::abs(levels[0].r[i] - heights[i] * 255) <= blockRange(heights, 128, 128, x, y) * 255 / 14 + 1.1f,
                "The field has the edited heights");
      }
    require(change > .1f, "The edit changes them");
    float mean = 0, meanTop = 0;
    for (const float v : levels[0].r)
      mean += v / float(levels[0].r.size());
    for (const float v : levels.back().r)
      meanTop += v / float(levels.back().r.size());
    require(levels.size() == source->pixels.mips.size() && std::abs(mean - meanTop) < 3,
            "Every level has the edited heights");
    const auto kept = deep.texture;
    std::weak_ptr<scene::Texture> dropped = thin.texture;
    {
      relief::Maps again;
      again.configure(settings);
      again.field(source, .25f);
      again.wait();
      again.collect();
      require(again.progress().full == 1 && files(cache) == 3 &&
                  fullCones(*again.field(source, .25f).texture, settings),
              "Edited cones come from the disk cache");
    }
    const auto count = maps.progress().maps;
    thin.texture.reset();
    for (uint32_t i = 0; i < relief::Maps::unusedCollects + 2; ++i)
      maps.collect();
    require(dropped.expired() && maps.progress().maps == count - 1 && maps.field(source, .25f).texture == kept,
            "A field no material keeps is let go");
    auto tile = heightMap(32, 0x72);
    require(maps.field(tile, .2f).cones && fullCones(*maps.field(tile, .2f).texture, settings),
            "A map of one tile is edited at once");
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
  edited(cache / "edited");
  swap(cache / "swap");
  std::filesystem::remove_all(cache);
  std::puts("SCCR field registry passed");
  return 0;
}
