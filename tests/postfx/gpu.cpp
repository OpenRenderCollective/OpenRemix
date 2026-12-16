#include "postfx/convolution.h"
#include "postfx/lens.h"
#include "postfx/lens_flare.h"
#include "postfx/meter.h"
#include "postfx/renderer.h"
#include "pathtrace/options.h"
#include "runtime/pipelines.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using namespace remix;
using namespace remix::postfx;
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
void check(VkResult r) {
  if (r) {
    std::fprintf(stderr, "Vulkan %d\n", r);
    std::exit(1);
  }
}
void barrier(VkCommandBuffer cmd) {
  VkMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0,
                       nullptr, 0, nullptr);
}
struct Fixture {
  VkInstance instance{};
  VkPhysicalDevice physical{};
  VkDevice device{};
  VkQueue queue{};
  uint32_t family{};
  VkCommandPool pool{};
  VkCommandBuffer cmd{};
  VkPhysicalDeviceMemoryProperties memory{};
  std::unique_ptr<pipeline::Service> pipelines;
  Fixture() {
    VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                          .pApplicationName = "Postfx deterministic GPU test",
                          .apiVersion = VK_API_VERSION_1_2};
    const char *layer = "VK_LAYER_KHRONOS_validation";
    bool validation = std::getenv("REMIX_VULKAN_VALIDATION");
    VkInstanceCreateInfo ci{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                            .pApplicationInfo = &app,
                            .enabledLayerCount = uint32_t(validation),
                            .ppEnabledLayerNames = &layer};
    check(vkCreateInstance(&ci, nullptr, &instance));
    uint32_t count = 0;
    check(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    require(count, "No GPU");
    std::vector<VkPhysicalDevice> devices(count);
    check(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    physical = devices[0];
    for (auto candidate : devices) {
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(candidate, &props);
      if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        physical = candidate;
        break;
      }
    }
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    while ((families[family].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) !=
           (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT))
      ++family;
    float priority = 1;
    VkDeviceQueueCreateInfo qi{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                               .queueFamilyIndex = family,
                               .queueCount = 1,
                               .pQueuePriorities = &priority};
    VkPhysicalDeviceFeatures features{};
    features.shaderStorageImageExtendedFormats = VK_TRUE;
    VkDeviceCreateInfo di{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                          .queueCreateInfoCount = 1,
                          .pQueueCreateInfos = &qi,
                          .pEnabledFeatures = &features};
    check(vkCreateDevice(physical, &di, nullptr, &device));
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    std::printf("GPU: %s\n", properties.deviceName);
    pipelines = std::make_unique<pipeline::Service>(device, properties, false);
    VkCommandPoolCreateInfo pi{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                               .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                               .queueFamilyIndex = family};
    check(vkCreateCommandPool(device, &pi, nullptr, &pool));
    VkCommandBufferAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                   .commandPool = pool,
                                   .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                   .commandBufferCount = 1};
    check(vkAllocateCommandBuffers(device, &ai, &cmd));
  }
  ~Fixture() {
    pipelines.reset();
    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
  }
  uint32_t type(uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
      if ((bits & (1 << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags)
        return i;
    require(false, "Memory type");
    return 0;
  }
  void begin() {
    check(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo b{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(cmd, &b));
    barrier(cmd);
  }
  void end() {
    check(vkEndCommandBuffer(cmd));
    VkSubmitInfo s{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    check(vkQueueSubmit(queue, 1, &s, {}));
    check(vkQueueWaitIdle(queue));
  }
  std::unique_ptr<Renderer> renderer(VkExtent2D size, bool bloom = true, std::shared_ptr<State> state = {},
                                     bool meter = true, MeterMode mode = MeterMode::MaterialNormalized) {
    auto r = std::make_unique<Renderer>();
    static unsigned id = 0;
    auto ticket = pipelines->prepare("fixture-" + std::to_string(++id), [&] {
      r->initialize(physical, device, family, size, size, meter, bloom, state, mode);
    });
    while (!ticket->ready())
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ticket->check();
    return r;
  }
};
struct Buffer {
  Fixture &f;
  VkBuffer handle{};
  VkDeviceMemory memory{};
  void *data{};
  Buffer(Fixture &f, size_t size, VkBufferUsageFlags usage = 0) : f(f) {
    VkBufferCreateInfo i{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                         .size = size,
                         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | usage};
    check(vkCreateBuffer(f.device, &i, nullptr, &handle));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(f.device, handle, &r);
    VkMemoryAllocateInfo a{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                           .allocationSize = r.size,
                           .memoryTypeIndex = f.type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    check(vkAllocateMemory(f.device, &a, nullptr, &memory));
    check(vkBindBufferMemory(f.device, handle, memory, 0));
    check(vkMapMemory(f.device, memory, 0, size, 0, &data));
  }
  ~Buffer() {
    vkUnmapMemory(f.device, memory);
    vkDestroyBuffer(f.device, handle, nullptr);
    vkFreeMemory(f.device, memory, nullptr);
  }
};
struct Texture {
  Fixture &f;
  VkImage image{};
  VkImageView view{};
  VkDeviceMemory memory{};
  VkExtent2D size;
  Texture(Fixture &f, VkExtent2D size) : f(f), size(size) {
    VkImageCreateInfo i{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                        .imageType = VK_IMAGE_TYPE_2D,
                        .format = VK_FORMAT_R32G32B32A32_SFLOAT,
                        .extent = {size.width, size.height, 1},
                        .mipLevels = 1,
                        .arrayLayers = 1,
                        .samples = VK_SAMPLE_COUNT_1_BIT,
                        .tiling = VK_IMAGE_TILING_OPTIMAL,
                        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    check(vkCreateImage(f.device, &i, nullptr, &image));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(f.device, image, &r);
    VkMemoryAllocateInfo a{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                           .allocationSize = r.size,
                           .memoryTypeIndex = f.type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    check(vkAllocateMemory(f.device, &a, nullptr, &memory));
    check(vkBindImageMemory(f.device, image, memory, 0));
    VkImageViewCreateInfo v{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                            .image = image,
                            .viewType = VK_IMAGE_VIEW_TYPE_2D,
                            .format = i.format,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    check(vkCreateImageView(f.device, &v, nullptr, &view));
    f.begin();
    VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                           .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                           .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                           .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .image = image,
                           .subresourceRange = v.subresourceRange};
    vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    f.end();
  }
  ~Texture() {
    vkDestroyImageView(f.device, view, nullptr);
    vkDestroyImage(f.device, image, nullptr);
    vkFreeMemory(f.device, memory, nullptr);
  }
  void upload(const std::vector<std::array<float, 4>> &pixels) {
    Buffer b(f, pixels.size() * 16);
    std::memcpy(b.data, pixels.data(), pixels.size() * 16);
    f.begin();
    VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {size.width, size.height, 1}};
    vkCmdCopyBufferToImage(f.cmd, b.handle, image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    barrier(f.cmd);
    f.end();
  }
};
float half(uint16_t h) {
  float value = std::ldexp(float(h & 1023), -24);
  unsigned e = (h >> 10) & 31;
  if (e)
    value = e == 31 ? INFINITY : std::ldexp(1.f + float(h & 1023) / 1024, int(e) - 15);
  return h & 0x8000 ? -value : value;
}
std::vector<float> readBloom(Fixture &f, Renderer &r, VkExtent2D size) {
  uint32_t w = std::max(1u, size.width / 2), h = std::max(1u, size.height / 2);
  Buffer b(f, w * h * 8);
  f.begin();
  VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
  vkCmdCopyImageToBuffer(f.cmd, r.bloomOutput().image, VK_IMAGE_LAYOUT_GENERAL, b.handle, 1, &copy);
  barrier(f.cmd);
  f.end();
  std::vector<float> result(w * h);
  for (size_t i = 0; i < result.size(); ++i)
    result[i] = half(static_cast<uint16_t *>(b.data)[i * 4]);
  return result;
}
// The convolution's RGBA16F result (n x n with wholeGrid, else n/2 + 2 square).
std::vector<std::array<float, 3>> readConvolution(Fixture &f, Convolution &c) {
  const VkExtent2D extent = c.outputSize();
  const uint32_t n = extent.width;
  Buffer b(f, size_t(n) * extent.height * 8);
  f.begin();
  VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .imageExtent = {extent.width, extent.height, 1}};
  vkCmdCopyImageToBuffer(f.cmd, c.outputImage(), VK_IMAGE_LAYOUT_GENERAL, b.handle, 1, &copy);
  barrier(f.cmd);
  f.end();
  std::vector<std::array<float, 3>> result(size_t(n) * extent.height);
  const auto *halves = static_cast<const uint16_t *>(b.data);
  for (size_t i = 0; i < result.size(); ++i)
    result[i] = {half(halves[i * 4]), half(halves[i * 4 + 1]), half(halves[i * 4 + 2])};
  return result;
}
// Convolution bloom: an n/2 x 9n/32 frame fills an n grid's half width, one
// grid texel a pixel, so impulses land on single texels. Positions are given
// for the 512 grid and scaled with it.
void convolutionTests(Fixture &f, uint32_t quality) {
  const uint32_t n = 512u << quality, s = n / 512;
  const VkExtent2D size{n / 2, n * 9 / 32};
  Texture frame(f, size);
  Convolution c(f.physical, f.device);
  c.wholeGrid(true);
  ConvolutionOptions options;
  options.quality = quality;
  options.dust = .2f;
  options.vanes = 3; // an odd count: the pattern is still point-symmetric
  auto run = [&](const std::vector<std::array<float, 4>> &pixels, const SkyMask &sky = {}) {
    frame.upload(pixels);
    for (unsigned attempt = 0;; ++attempt) {
      f.begin();
      const bool ready = c.record(f.cmd, 0, frame.view, VK_IMAGE_LAYOUT_GENERAL, size, options, true, sky);
      f.end();
      if (ready)
        break;
      require(attempt < 10000 && c.failure().empty(), "Convolution bloom pipelines never became ready");
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return readConvolution(f, c);
  };
  auto at = [&](const std::vector<std::array<float, 3>> &image, int x, int y) { return image[size_t(y) * n + x]; };
  std::vector<std::array<float, 4>> pixels(size.width * size.height, {0, 0, 0, 1});
  // An impulse: the kernel itself, all of its light kept (the grid is
  // circular) and the light of each channel the impulse's.
  pixels[40 * s * size.width + 64 * s] = {1000, 1000, 1000, 1};
  const auto kernel = run(pixels);
  require(c.gridSize() == n && c.outputSize().width == n, "Convolution bloom used the wrong grid");
  require(std::abs(c.uvScale(0) - .5f) < 1e-6f && std::abs(c.uvScale(1) - 144.f / 512) < 1e-6f,
          "Convolution bloom places the frame on half the grid");
  double sums[3]{};
  float peak = 0;
  int peakX = 0, peakY = 0;
  for (uint32_t y = 0; y < n; ++y)
    for (uint32_t x = 0; x < n; ++x) {
      const auto v = at(kernel, x, y);
      for (int k = 0; k < 3; ++k) {
        require(std::isfinite(v[k]) && v[k] >= 0, "Convolution bloom produced an invalid value");
        sums[k] += v[k];
      }
      if (v[1] > peak) {
        peak = v[1];
        peakX = int(x);
        peakY = int(y);
      }
    }
  for (double sum : sums)
    require(std::abs(sum / 1000 - 1) < .01, "Convolution bloom's kernel does not keep the light it spreads");
  require(peakX == int(64 * s) && peakY == int(40 * s) && peak < 1000,
          "Convolution bloom's kernel is not centred on its source");
  // A real aperture's diffraction pattern is point-symmetric.
  for (auto [dx, dy] : {std::pair{3, 1}, {9, -4}, {20, 7}, {0, 30}}) {
    const int x0 = int(64 * s), y0 = int(40 * s);
    const auto a = at(kernel, x0 + dx, y0 + dy), b = at(kernel, x0 - dx, y0 - dy);
    for (int k = 0; k < 3; ++k)
      require(std::abs(a[k] - b[k]) <= .02f * std::max(a[k], b[k]) + .01f,
              "Convolution bloom's pattern is not point-symmetric");
  }
  // Linear and shift-invariant per channel (which checks the packing of two
  // channels into one transform): two coloured impulses give the sum of the
  // kernel moved to each, scaled by each channel.
  pixels[40 * s * size.width + 64 * s] = {300, 600, 900, 1};
  pixels[100 * s * size.width + 180 * s] = {800, 200, 50, 1};
  const auto pair = run(pixels);
  const float first[3] = {.3f, .6f, .9f}, second[3] = {.8f, .2f, .05f};
  float worst = 0;
  for (uint32_t y = 0; y < n; y += 3 * s)
    for (uint32_t x = 0; x < n; x += 3 * s) {
      const auto expectedFirst = at(kernel, x, y);
      const auto expectedSecond = at(kernel, (x + n - 116 * s) % n, (y + n - 60 * s) % n);
      const auto actual = at(pair, x, y);
      for (int k = 0; k < 3; ++k)
        worst = std::max(worst, std::abs(actual[k] - (first[k] * expectedFirst[k] + second[k] * expectedSecond[k])));
    }
  require(worst < .004f * peak + .05f, "Convolution bloom is not a per-channel convolution");
  // A flat white frame stays white and keeps most of its light away from the
  // frame's edges (the rest spreads past them).
  std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{1, 1, 1, 1});
  const auto flat = run(pixels);
  const auto centre = at(flat, 128 * s, 72 * s);
  require(centre[1] > .8f && centre[1] <= 1.01f && std::abs(centre[0] - centre[1]) < .03f &&
              std::abs(centre[2] - centre[1]) < .03f,
          "Convolution bloom does not keep a flat frame's light and white balance");
  std::printf("Convolution bloom %u: kernel peak %.2f of 1000, flat centre %.4f %.4f %.4f, linearity error %.4f, "
              "memory %llu bytes\n",
              n, peak, centre[0], centre[1], centre[2], worst, (unsigned long long)c.memoryBytes());

  // Not the whole grid (as rendered): only the frame's rows go back through
  // the transforms, and the result holds the frame's region and a margin,
  // the same light there as the whole grid's.
  {
    c.wholeGrid(false);
    std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
    pixels[40 * s * size.width + 64 * s] = {300, 600, 900, 1};
    pixels[100 * s * size.width + 180 * s] = {800, 200, 50, 1};
    const auto region = run(pixels);
    const VkExtent2D extent = c.outputSize();
    require(extent.width == n / 2 + 2 && extent.height == n / 2 + 2,
            "Convolution bloom's result is not the frame's region");
    require(std::abs(c.uvScale(0) - float(size.width) / extent.width) < 1e-6f &&
                std::abs(c.uvScale(1) - float(size.height) / extent.height) < 1e-6f,
            "Convolution bloom's region has the wrong UV scale");
    float difference = 0;
    for (uint32_t y = 0; y < size.height + 2; ++y)
      for (uint32_t x = 0; x < size.width + 2; ++x) {
        const auto a = region[size_t(y) * extent.width + x], b = at(pair, x, y);
        for (int k = 0; k < 3; ++k)
          difference = std::max(difference, std::abs(a[k] - b[k]));
      }
    require(difference < .002f * peak + .01f, "Convolution bloom's frame rows differ from the whole grid's");
    c.wholeGrid(true);
  }

  // The sky mask: the left half is sky (the camera ray missed), the right
  // half geometry. Of three impulses, the one on the sun's disc and the one on
  // geometry spread; the one on the rest of the sky does not.
  {
    Texture depth(f, size);
    std::vector<std::array<float, 4>> depths(size.width * size.height);
    for (uint32_t y = 0; y < size.height; ++y)
      for (uint32_t x = 0; x < size.width; ++x)
        depths[y * size.width + x] = {x < size.width / 2 ? 1e10f : 5.f, 0, 0, 1};
    depth.upload(depths);
    SkyMask sky{.depth = depth.view, .guides = size, .sunDiameter = 2};
    // NDC (x, y) looks along (x, y, 1): (x, y, 0, 1) and (x, y, 1, 1) map to
    // (x, y, 1) / 1 and / 0 (pathtrace.comp's camera rays use z 0 and .99999).
    const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, -1, 0, 0, 1, 1};
    std::memcpy(sky.inverseCamera, camera, sizeof(camera));
    const float sunX = ((64.f * s + .5f) / size.width) * 2 - 1, sunY = ((40.f * s + .5f) / size.height) * 2 - 1;
    sky.sun[0] = sunX;
    sky.sun[1] = sunY;
    sky.sun[2] = 1;
    std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
    pixels[40 * s * size.width + 64 * s] = {1000, 1000, 1000, 1};  // the sun
    pixels[100 * s * size.width + 32 * s] = {1000, 1000, 1000, 1}; // sky
    pixels[100 * s * size.width + 200 * s] = {1000, 1000, 1000, 1}; // geometry
    options.skyMask = true;
    const auto maskedImage = run(pixels, sky);
    require(c.mask() != VK_NULL_HANDLE, "Convolution bloom's sky mask was not applied");
    double energy = 0;
    for (const auto &v : maskedImage)
      energy += v[1];
    const float sun = at(maskedImage, 64 * s, 40 * s)[1], skyPixel = at(maskedImage, 32 * s, 100 * s)[1],
                geometry = at(maskedImage, 200 * s, 100 * s)[1];
    require(std::abs(energy / 2000 - 1) < .02, "Convolution bloom's sky mask spread the wrong light");
    require(std::abs(sun / peak - 1) < .05 && std::abs(geometry / peak - 1) < .05 && skyPixel < .05f * peak,
            "Convolution bloom's sky mask did not keep the sun and geometry and leave the sky out");
    // Off again: all three spread.
    options.skyMask = false;
    const auto unmasked = run(pixels, sky);
    require(c.mask() == VK_NULL_HANDLE && at(unmasked, 32 * s, 100 * s)[1] > .9f * peak,
            "Convolution bloom's sky mask stayed on");
    std::printf("Convolution bloom sky mask: sun %.2f, sky %.4f, geometry %.2f of peak %.2f\n", sun, skyPixel,
                geometry, peak);
  }

  // A kernel image: a single centred pixel spreads nothing.
  const std::string path = "convolution-test-kernel.hdr";
  {
    std::ofstream file(path, std::ios::binary);
    file << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 9 +X 9\n";
    for (int i = 0; i < 81; ++i) {
      const unsigned char rgbe[4] = {
          static_cast<unsigned char>(i == 40 ? 128 : 0), static_cast<unsigned char>(i == 40 ? 128 : 0),
          static_cast<unsigned char>(i == 40 ? 128 : 0), static_cast<unsigned char>(i == 40 ? 129 : 0)};
      file.write(reinterpret_cast<const char *>(rgbe), 4);
    }
  }
  options.kernelPath = path;
  options.kernelIsAperture = false;
  options.size = 1024.f / float(n); // one image pixel per grid texel
  std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
  pixels[40 * s * size.width + 64 * s] = {1000, 500, 250, 1};
  const auto identity = run(pixels);
  std::remove(path.c_str());
  require(c.failure().empty(), "Convolution bloom could not read its kernel image");
  const auto centreTexel = at(identity, 64 * s, 40 * s), beside = at(identity, 64 * s + 1, 40 * s);
  require(std::abs(centreTexel[0] - 1000) < 2 && std::abs(centreTexel[1] - 500) < 1 &&
              std::abs(centreTexel[2] - 250) < 1 && beside[0] < .5f,
          "Convolution bloom's kernel image was not used as the kernel");
  options.kernelPath = "missing-convolution-kernel.png";
  run(pixels);
  require(!c.failure().empty(), "Convolution bloom did not report an unreadable kernel image");
}
// Lens flares: lights of known flux, and the ghosts they leave.
struct FlareFixture {
  using Pixels = std::vector<std::array<float, 4>>;
  using Image = std::vector<std::array<float, 3>>;
  Fixture &f;
  VkExtent2D size;
  Texture frame;
  Buffer exposure;
  LensFlare flare;
  LensFlareOptions options;
  float seconds = .02f;
  FlareFixture(Fixture &f, VkExtent2D size)
      : f(f), size(size), frame(f, size), exposure(f, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
        flare(f.physical, f.device) {
    setExposure(1);
    options.threshold = 0;
    options.blades = 0;
    options.intensity = 1e9f; // no ghost too faint to draw
  }
  void setExposure(float value) {
    const float state[4] = {value, value, 1, 0};
    std::memcpy(exposure.data, state, sizeof(state));
  }
  Pixels black() const { return Pixels(size.width * size.height, {0, 0, 0, 1}); }
  // Keeps the ghosts of the tests' lights clear of a half float's smallest values.
  static constexpr float unit = 100;
  // A light of `radiance` units x 16 pixels centred at (x, y), which need not be whole pixels.
  void light(Pixels &pixels, float x, float y, std::array<float, 3> radiance) const {
    for (int j = 0; j < int(size.height); ++j)
      for (int i = 0; i < int(size.width); ++i) {
        const float w = std::clamp(std::min(i + 1.f, x + 2) - std::max(float(i), x - 2), 0.f, 1.f) *
                        std::clamp(std::min(j + 1.f, y + 2) - std::max(float(j), y - 2), 0.f, 1.f);
        for (int c = 0; c < 3; ++c)
          pixels[j * size.width + i][c] += w * radiance[c] * unit;
      }
  }
  Image run(const Pixels &pixels, bool reset = true) {
    frame.upload(pixels);
    for (unsigned attempt = 0;; ++attempt) {
      f.begin();
      const bool ready = flare.record(f.cmd, 0,
                                      {.view = frame.view,
                                       .display = size,
                                       .exposureState = exposure.handle,
                                       .automatic = true,
                                       .seconds = seconds,
                                       .reset = reset},
                                      options, true);
      f.end();
      if (ready && settled)
        break;
      // A changed lens is made on a thread: the last one draws until then.
      settled = ready && attempt > 0 && waited > 60;
      ++waited;
      require(attempt < 5000, flare.failure().empty() ? "Lens flares never became ready" : flare.failure().c_str());
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return read();
  }
  // After a change to the lens itself.
  void changeLens() { settled = false, waited = 0; }
  Image read() {
    const auto extent = flare.outputSize();
    Buffer b(f, size_t(extent.width) * extent.height * 8);
    f.begin();
    VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {extent.width, extent.height, 1}};
    vkCmdCopyImageToBuffer(f.cmd, flare.outputImage(), VK_IMAGE_LAYOUT_GENERAL, b.handle, 1, &copy);
    barrier(f.cmd);
    f.end();
    Image result(size_t(extent.width) * extent.height);
    const auto *halves = static_cast<const uint16_t *>(b.data);
    for (size_t i = 0; i < result.size(); ++i)
      for (int c = 0; c < 3; ++c)
        result[i][c] = half(halves[i * 4 + c]) / unit;
    return result;
  }
  bool settled = false;
  unsigned waited = 0;
};
double flareSum(const FlareFixture::Image &image, int channel = 1) {
  double sum = 0;
  for (const auto &v : image) {
    require(std::isfinite(v[channel]) && v[channel] >= 0, "A lens flare is not finite or is negative");
    sum += v[channel];
  }
  return sum;
}
// The difference between two images over their mean sum; `x`, `y`: the second mirrored.
double flareDifference(const FlareFixture::Image &a, const FlareFixture::Image &b, VkExtent2D size, bool x = false,
                       bool y = false) {
  double difference = 0;
  for (uint32_t j = 0; j < size.height; ++j)
    for (uint32_t i = 0; i < size.width; ++i)
      difference += std::abs(a[j * size.width + i][1] -
                             b[(y ? size.height - 1 - j : j) * size.width + (x ? size.width - 1 - i : i)][1]);
  return difference / (.5 * (flareSum(a) + flareSum(b)));
}
void lensFlareTests(Fixture &f) {
  const VkExtent2D size{640, 360};
  FlareFixture t(f, size);
  // Nothing bright enough: nothing at all.
  t.options.threshold = 4;
  auto pixels = t.black();
  require(flareSum(t.run(pixels)) == 0, "A black frame flared");
  std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{1.5f, 1.5f, 1.5f, 1});
  require(flareSum(t.run(pixels)) == 0, "A frame below the threshold flared");
  // The threshold is after exposure.
  t.setExposure(8);
  require(flareSum(t.run(pixels)) > 0, "The threshold ignored the exposure");
  t.setExposure(1);
  t.options.threshold = 0;

  // The total, against rays traced on the CPU, for each lens on and off the axis.
  const auto extent = [&] { return t.flare.outputSize(); };
  for (uint32_t lens = 0; lens < optics::builtinCount; ++lens) {
    t.options.lens = lens;
    t.changeLens();
    std::string error;
    const auto model = optics::build(optics::builtin(lens), {.wavelengths = 5}, error);
    for (const auto &at : {std::array<float, 2>{320, 180}, std::array<float, 2>{410, 130}}) {
      pixels = t.black();
      t.light(pixels, at[0], at[1], {1000, 1000, 1000});
      const auto image = t.run(pixels);
      const float pixel = optics::sensorWidth / float(size.width);
      const double sx = (at[0] - 320) * pixel, sy = (at[1] - 180) * pixel, radius = std::hypot(sx, sy);
      const double cosine = radius > 0 ? sx / radius : 1, sine = radius > 0 ? sy / radius : 0;
      double expected[3]{};
      constexpr int n = 96;
      const double reach = 1.4 * model.surfaces[0].semi, cell = 2 * reach / n;
      for (const auto &ghost : model.ghosts)
        for (uint32_t k = 0; k < model.wavelengths; ++k)
          for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
              const auto ray = optics::trace(model, ghost.first, ghost.second, k, -reach + (i + .5) * cell,
                                             -reach + (j + .5) * cell, radius / model.focal);
              bool open = ray.valid && ray.clip <= 1;
              for (const auto &s : ray.stop)
                open = open && s[0] * s[0] + s[1] * s[1] <= 1;
              const double x = cosine * ray.x - sine * ray.y, y = sine * ray.x + cosine * ray.y;
              if (!open || std::abs(x) > 18 || std::abs(y) > 18 * 360. / 640)
                continue;
              for (int c = 0; c < 3; ++c)
                expected[c] += ray.reflection * ghost.transmission[k] * model.normalization[k] *
                               model.colour[k][size_t(c)] * cell * cell;
            }
      double worst = 0;
      for (int c = 0; c < 3; ++c)
        worst = std::max(worst, std::abs(flareSum(image, c) / 16000 / expected[c] - 1));
      std::printf("Lens flare, %s, light at %.0f,%.0f: %.5f of its flux (CPU %.5f), off by %.1f%%\n",
                  optics::builtin(lens).name.c_str(), at[0], at[1], flareSum(image) / 16000, expected[1], 100 * worst);
      require(worst < .1, "A lens flare's light is not what the lens reflects");
    }
  }
  t.options.lens = 0;
  t.changeLens();

  // Symmetry: a light in the middle, and one mirrored.
  pixels = t.black();
  t.light(pixels, 320, 180, {1000, 1000, 1000});
  const auto centred = t.run(pixels);
  const double across = flareDifference(centred, centred, extent(), true),
               down = flareDifference(centred, centred, extent(), false, true);
  std::printf("Lens flare symmetry: %.4f across, %.4f down\n", across, down);
  require(across < .05 && down < .05, "A light on the axis does not flare symmetrically");
  pixels = t.black();
  t.light(pixels, 200, 100, {1000, 1000, 1000});
  const auto left = t.run(pixels);
  pixels = t.black();
  t.light(pixels, 440, 100, {1000, 1000, 1000});
  const double mirrored = flareDifference(left, t.run(pixels), extent(), true);
  std::printf("Lens flare mirrored: %.4f\n", mirrored);
  require(mirrored < .05, "A mirrored light's flare is not mirrored");
  // Linear in the light, by channel.
  pixels = t.black();
  t.light(pixels, 200, 100, {2000, 500, 0});
  const auto tinted = t.run(pixels);
  require(std::abs(flareSum(tinted, 0) / flareSum(left, 0) - 2) < .02 &&
              std::abs(flareSum(tinted, 1) / flareSum(left, 1) - .5) < .01 && flareSum(tinted, 2) == 0,
          "A lens flare is not proportional to its light");
  // A second light adds its own.
  pixels = t.black();
  t.light(pixels, 200, 100, {1000, 1000, 1000});
  t.light(pixels, 440, 100, {1000, 1000, 1000});
  require(std::abs(flareSum(t.run(pixels)) / flareSum(left) - 2) < .03, "Two lights do not flare as two");
  // Moving by a quarter of a pixel across several tiles never makes it jump.
  double step = 0;
  FlareFixture::Image last;
  for (int i = 0; i < 64; ++i) {
    pixels = t.black();
    t.light(pixels, 200 + .25f * float(i), 100 + .1f * float(i), {1000, 1000, 1000});
    auto image = t.run(pixels, i == 0);
    if (i)
      step = std::max(step, flareDifference(last, image, extent()));
    last = std::move(image);
  }
  std::printf("Lens flare greatest step: %.4f\n", step);
  require(step < .08, "A slowly moving light's flare jumps");
  // A light that goes out fades, by the clock; after a reset it is simply gone.
  const double lit = flareSum(last);
  t.seconds = .1f;
  pixels = t.black();
  const double faded = flareSum(t.run(pixels, false));
  require(std::abs(faded / lit - std::exp(-1.)) < .01, "A light that went out does not fade as it should");
  require(flareSum(t.run(pixels, true)) == 0, "A flare outlived a camera cut");
  t.seconds = .02f;
  // Ghosts too faint to show are left out, and those left add up to nearly all.
  pixels = t.black();
  t.light(pixels, 200, 100, {1e4f, 1e4f, 1e4f});
  t.options.intensity = 1;
  const double drawn = flareSum(t.run(pixels)) / (10 * flareSum(left));
  std::printf("Lens flare without its faint ghosts: %.4f\n", drawn);
  require(drawn > .9 && drawn < 1.01, "Leaving out faint ghosts changed the flare");
  pixels = t.black();
  t.light(pixels, 200, 100, {1e-4f, 1e-4f, 1e-4f});
  require(flareSum(t.run(pixels)) == 0, "Ghosts too faint to show were drawn");
  t.options.intensity = 1e9f;
  // Hostile pixels are ignored.
  pixels = t.black();
  t.light(pixels, 200, 100, {1000, 1000, 1000});
  pixels[50 * size.width + 500] = {NAN, INFINITY, -1, 1};
  require(std::abs(flareSum(t.run(pixels)) / flareSum(left) - 1) < .01, "An invalid pixel changed the flare");

  // A prescription file, and one that is not there.
  const std::string path = "lens-flare-test.txt";
  {
    std::ofstream file(path);
    file << "name Singlet\n50 5 1.5168 64.17 20\n-50 2 1 0 20\nstop 0 10\n";
  }
  t.options.path = path;
  t.changeLens();
  require(flareSum(t.run(pixels)) > 0 && t.flare.failure().empty(), "A prescription file was not used");
  std::remove(path.c_str());
  t.options.path = "missing-lens.txt";
  t.changeLens();
  require(flareSum(t.run(pixels)) > 0 && !t.flare.failure().empty(), "A missing prescription was not reported");
  std::printf("Lens flare memory: %llu bytes\n", (unsigned long long)t.flare.memoryBytes());
}
// A finished frame lens flares are drawn over: RGBA32F, so that the tests see the curve alone.
struct FrameTarget {
  Fixture &f;
  VkExtent2D size;
  VkImage image{};
  VkDeviceMemory memory{};
  VkImageView view{};
  VkRenderPass pass{};
  VkFramebuffer framebuffer{};
  static constexpr VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
  FrameTarget(Fixture &f, VkExtent2D size) : f(f), size(size) {
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                 .imageType = VK_IMAGE_TYPE_2D,
                                 .format = format,
                                 .extent = {size.width, size.height, 1},
                                 .mipLevels = 1,
                                 .arrayLayers = 1,
                                 .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .tiling = VK_IMAGE_TILING_OPTIMAL,
                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    check(vkCreateImage(f.device, &info, nullptr, &image));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(f.device, image, &r);
    const VkMemoryAllocateInfo a{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = r.size,
                                 .memoryTypeIndex = f.type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    check(vkAllocateMemory(f.device, &a, nullptr, &memory));
    check(vkBindImageMemory(f.device, image, memory, 0));
    const VkImageViewCreateInfo v{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                  .image = image,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                  .format = format,
                                  .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    check(vkCreateImageView(f.device, &v, nullptr, &view));
    const VkAttachmentDescription attachment{.format = format,
                                             .samples = VK_SAMPLE_COUNT_1_BIT,
                                             .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                             .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                             .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                             .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                             .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
                                             .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       .colorAttachmentCount = 1,
                                       .pColorAttachments = &reference};
    constexpr VkAccessFlags any = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    const VkSubpassDependency dependencies[] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, any, any, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, any, any, 0}};
    const VkRenderPassCreateInfo p{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1,
                                   .pAttachments = &attachment,
                                   .subpassCount = 1,
                                   .pSubpasses = &subpass,
                                   .dependencyCount = 2,
                                   .pDependencies = dependencies};
    check(pipeline::createRenderPass(f.device, &p, nullptr, &pass));
    const VkFramebufferCreateInfo b{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = pass,
                                    .attachmentCount = 1,
                                    .pAttachments = &view,
                                    .width = size.width,
                                    .height = size.height,
                                    .layers = 1};
    check(vkCreateFramebuffer(f.device, &b, nullptr, &framebuffer));
  }
  ~FrameTarget() {
    vkDestroyFramebuffer(f.device, framebuffer, nullptr);
    pipeline::destroyRenderPass(f.device, pass, nullptr);
    vkDestroyImageView(f.device, view, nullptr);
    vkDestroyImage(f.device, image, nullptr);
    vkFreeMemory(f.device, memory, nullptr);
  }
};
using Colour = std::array<float, 3>;
// pathtrace/shaders/display.glsl's displayColor.
Colour displayed(Colour c, const scene::DisplayOutput &d) {
  const float peak = d.hdr10 ? d.peakNits / d.paperWhiteNits : 1;
  const auto times = [](const float(&columns)[3][3], Colour v) {
    Colour out{};
    for (int row = 0; row < 3; ++row)
      for (int column = 0; column < 3; ++column)
        out[row] += columns[column][row] * v[column];
    return out;
  };
  static const float inset[3][3] = {
      {.72634649f, .13423698f, .07263955f}, {.16665483f, .70013888f, .06012051f}, {.10699868f, .16562414f, .86723994f}};
  static const float outset[3][3] = {{1.45021560f, -.25347057f, -.10389769f},
                                     {-.33533138f, 1.51071102f, -.07664130f},
                                     {-.11488422f, -.25724045f, 1.18053899f}};
  if (d.prism && !d.prismBt709)
    c = times(inset, c);
  for (auto &x : c) {
    if (!d.prism)
      x = std::clamp(x, 0.f, peak);
    else if (x > .18f) {
      const float t = (x - .18f) / (peak - .18f);
      x = .18f + (peak - .18f) * t / (1 + t * std::exp(-.01f / (t * t)));
    }
  }
  if (d.prism && !d.prismBt709)
    c = times(outset, c);
  for (auto &x : c)
    x = std::copysign(std::pow(std::abs(x), 1 / 2.2f), x);
  return c;
}
// Lens flares over a finished frame: it must become what tone mapping the
// scene and the flare together makes.
void lensFlareOverTests(Fixture &f) {
  const VkExtent2D size{256, 144};
  const size_t count = size_t(size.width) * size.height;
  auto r = f.renderer(size, false, {}, false);
  Texture hdr(f, size);
  FrameTarget target(f, size);
  std::vector<std::array<float, 4>> light(count, {0, 0, 0, 1});
  for (uint32_t y = 50; y < 54; ++y)
    for (uint32_t x = 80; x < 84; ++x)
      light[y * size.width + x] = {1000, 900, 800, 1};
  hdr.upload(light);
  TraceOptions o;
  o.bloom = o.autoExposure = o.contrast = false;
  o.exposure = 2;
  o.lensFlare = true;
  o.lensFlareIntensity = 20;
  const auto run = [&](const std::vector<Colour> &frame, const scene::DisplayOutput &display, bool wanted = true) {
    Buffer b(f, count * 16);
    auto *texels = static_cast<std::array<float, 4> *>(b.data);
    for (size_t i = 0; i < count; ++i)
      texels[i] = {frame[i][0], frame[i][1], frame[i][2], .5f};
    for (unsigned attempt = 0;; ++attempt) {
      r->selectFrame(0);
      f.begin();
      r->begin(f.cmd);
      // Long enough a frame for a light to have brightened fully.
      r->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {3, 0}, true, false, 10);
      const bool deferred = r->deferLensFlare(target.pass, FrameTarget::format);
      require(wanted || !deferred, "A flare that is off was deferred");
      VkImageMemoryBarrier general{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = target.image,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &general);
      VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .imageExtent = {size.width, size.height, 1}};
      vkCmdCopyBufferToImage(f.cmd, b.handle, target.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      barrier(f.cmd);
      if (deferred) {
        r->captureLensFlareTarget(f.cmd, target.image, VK_IMAGE_LAYOUT_GENERAL);
        const VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                          .renderPass = target.pass,
                                          .framebuffer = target.framebuffer,
                                          .renderArea = {{0, 0}, size}};
        vkCmdBeginRenderPass(f.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
        r->drawLensFlare(f.cmd, display);
        vkCmdEndRenderPass(f.cmd);
        barrier(f.cmd);
        vkCmdCopyImageToBuffer(f.cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, b.handle, 1, &copy);
        barrier(f.cmd);
      }
      f.end();
      if (deferred || !wanted)
        break;
      require(attempt < 5000, "Lens flares over raster never became ready");
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::vector<Colour> result(count);
    for (size_t i = 0; i < count; ++i) {
      require(!wanted || texels[i][3] == .5f, "Lens flares over raster changed the frame's alpha");
      result[i] = {texels[i][0], texels[i][1], texels[i][2]};
    }
    return result;
  };
  scene::DisplayOutput plain{.prism = false};
  // Over black and without the tone curve: the flare itself.
  auto flare = run(std::vector<Colour>(count, Colour{}), plain);
  size_t flared = 0;
  float brightest = 0;
  for (auto &pixel : flare) {
    for (auto &x : pixel)
      x = std::pow(x, 2.2f);
    flared += pixel[1] > .01f;
    brightest = std::max(brightest, pixel[1]);
  }
  std::printf("Lens flare over raster: %zu pixels above .01, brightest %.3f\n", flared, brightest);
  require(flared > 200, "The flare over raster is too faint to test");
  std::vector<Colour> scene(count);
  for (uint32_t y = 0; y < size.height; ++y)
    for (uint32_t x = 0; x < size.width; ++x) {
      const float level = std::exp2(float(x) / size.width * 10 - 8); // 1/256 to 4
      scene[y * size.width + x] = {level, level * (.4f + .6f * y / size.height), level * .7f};
    }
  for (const auto &display :
       {plain, scene::DisplayOutput{}, scene::DisplayOutput{.prismBt709 = true}, scene::DisplayOutput{.hdr10 = true},
        scene::DisplayOutput{.hdr10 = true, .prismBt709 = true}})
    for (const bool contrast : {false, true}) {
      o.contrast = contrast;
      o.contrastAmount = 1.3f;
      const auto shown = [&](Colour c) {
        if (contrast)
          for (auto &x : c)
            x = std::pow(x / .18f, o.contrastAmount) * .18f;
        return displayed(c, display);
      };
      std::vector<Colour> before(count);
      for (size_t i = 0; i < count; ++i)
        before[i] = shown(scene[i]);
      const auto after = run(before, display);
      float worst = 0, most = 0;
      for (size_t i = 0; i < count; ++i) {
        if (std::max({flare[i][0], flare[i][1], flare[i][2]}) > .99f)
          continue; // clipped when it was measured
        const auto expected = shown({scene[i][0] + flare[i][0], scene[i][1] + flare[i][1], scene[i][2] + flare[i][2]});
        for (int c = 0; c < 3; ++c) {
          worst = std::max(worst, std::abs(after[i][c] - expected[c]));
          most = std::max(most, std::abs(after[i][c] - before[i][c]));
        }
      }
      std::printf("Lens flare over raster, display %u, contrast %d: off by %.5f, changed by %.3f\n", display.mode(),
                  contrast, worst, most);
      require(worst < .004f && most > .05f, "A flare over raster differs from one in the composite");
    }
  o.lensFlare = false;
  run(scene, plain, false);
}
int main() {
  Fixture f;
  lensFlareTests(f);
  lensFlareOverTests(f);
  for (uint32_t quality = 0; quality < 3; ++quality)
    convolutionTests(f, quality);
  {
    const VkExtent2D size{32, 24};
    auto r = f.renderer(size, false, {}, true, MeterMode::SceneRadiance);
    require(!r->materialGuide() && !r->needsGuide(), "Radiance metering allocates no material guide");
    Texture hdr(f, size), reflected(f, size);
    TraceOptions options;
    options.bloom = false;
    options.autoExposureTarget = .18f;
    options.autoExposureCentre = 0;
    options.autoExposureMinEv = -8;
    options.autoExposureMaxEv = 4;
    uint64_t epoch = 0;
    auto run = [&](float light, float alpha, float specular, bool reset, float seconds = .1f) {
      hdr.upload(std::vector<std::array<float, 4>>(size.width * size.height, {light, light, light, alpha}));
      reflected.upload(std::vector<std::array<float, 4>>(size.width * size.height, {specular, specular, specular, 1}));
      r->selectFrame(0);
      f.begin();
      r->begin(f.cmd);
      if (reset)
        ++epoch;
      r->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(options), {1, epoch}, true, false, seconds, 0,
                {VK_IMAGE_LAYOUT_GENERAL, {{}, reflected.view, VK_IMAGE_LAYOUT_GENERAL}});
      f.end();
      r->selectFrame(0);
      return r->statistics();
    };
    require(std::abs(run(.18f, 1, 0, true).exposure - 1) < .0001f, "Neutral scene radiance meters to unity");
    require(std::abs(run(.09f, .5f, 0, true).exposure - 1) < .0001f,
            "MSAA coverage is unpremultiplied before metering");
    require(std::abs(run(.18f, 1, .18f, true).exposure - .5f) < .0001f, "Composited reflection radiance participates");
    const auto bright = run(2, 1, 0, true);
    const auto dark = run(.02f, 1, 0, false);
    const float expected = bright.exposure + (9 - bright.exposure) * adaptation(.1f, options.autoExposureSpeed);
    require(std::abs(dark.exposure - expected) < .001f && dark.exposure < dark.target,
            "Radiance adaptation is time based and approaches the new target without snapping");
    const auto empty = run(10000, 0, 0, false);
    require(std::abs(empty.exposure - dark.exposure) < .0001f && !empty.adapting,
            "An empty background retains exposure instead of metering its clear color");
    const auto resumed = run(.18f, 1, 0, false);
    require(resumed.exposure > 1 && resumed.exposure < empty.exposure,
            "Returning from an empty background resumes adaptation without resetting it");
    std::printf("Radiance meter: neutral/coverage/reflections, adaptation %.6f -> %.6f, memory %llu bytes\n",
                bright.exposure, dark.exposure, (unsigned long long)r->statistics().memoryBytes);
  }
  for (VkExtent2D size : {VkExtent2D{1, 1}, VkExtent2D{3, 7}, VkExtent2D{65, 49}, VkExtent2D{128, 128}}) {
    auto r = f.renderer(size);
    Texture hdr(f, size);
    TraceOptions o;
    o.autoExposureMinEv = -2;
    o.autoExposureMaxEv = 2; // This analytic fixture expects the explicit 4x night cap.
    std::vector<std::array<float, 4>> pixels(size.width * size.height);
    uint64_t epoch = 0;
    auto run = [&](float albedo, bool changed = true, bool reset = true, float seconds = 1.f / 60) {
      r->selectFrame(0);
      f.begin();
      r->begin(f.cmd);
      const VkClearColorValue color{{albedo, albedo, albedo, 1}};
      const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(f.cmd, r->materialInput().image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
      barrier(f.cmd);
      if (reset)
        ++epoch;
      r->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {1, epoch}, changed, false, seconds);
      f.end();
      r->selectFrame(0);
      return r->statistics();
    };
    for (float albedo : {.0625f, .25f, 1.f}) {
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{albedo, albedo, albedo, 1});
      hdr.upload(pixels);
      auto s = run(albedo);
      require(std::abs(s.exposure - .2f / .18f) < .001f, "GPU material compensation");
    }
    for (unsigned channel = 0; channel < 3; ++channel) {
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
      for (auto &p : pixels)
        p[channel] = 3;
      hdr.upload(pixels);
      require(std::abs(run(1).exposure - .2f / .18f) < .001f, "GPU equal RGB metering");
    }
    std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{NAN, 0, 0, 1});
    hdr.upload(pixels);
    require(std::abs(run(1).exposure - .2f / .18f) < .001f, "GPU invalid frame retention");
    std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
    hdr.upload(pixels);
    require(run(1).exposure == 4, "GPU night cap");
    std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{1, 1, 1, 1});
    hdr.upload(pixels);
    for (unsigned i = 0; i < 120; ++i)
      run(1, false, false);
    auto s = r->statistics();
    float expected = .2f / .18f + (4 - .2f / .18f) * std::exp(-4.f);
    require(std::abs(s.exposure - expected) < .001f, "GPU cached-frame convergence");
    if (size.width > 4) {
      o.autoExposureCentre = .75f;
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{.1, .1, .1, 1});
      pixels[pixels.size() / 2] = {10000, 10000, 10000, 1};
      hdr.upload(pixels);
      Meter meter;
      for (unsigned y = 0; y < size.height; ++y)
        for (unsigned x = 0; x < size.width; ++x) {
          auto p = pixels[y * size.width + x];
          meter.sample({p[0], p[1], p[2]}, {1, 1, 1}, x, y, {size.width, size.height}, o.autoExposureCentre);
        }
      Exposure reference;
      reference.resolve(meter, .2, -16, 2, 1);
      require(std::abs(run(1).exposure - reference.current) < .002f, "GPU geometric mean/center weight");
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
      pixels[(size.height / 2) * size.width + size.width / 2] = {100, 100, 100, 1};
      hdr.upload(pixels);
      run(1);
      auto impulse = readBloom(f, *r, size);
      double energy = 0;
      for (float value : impulse) {
        require(std::isfinite(value) && value >= 0, "Invalid bloom impulse");
        energy += value;
      }
      require(energy > 0 && *std::max_element(impulse.begin(), impulse.end()) < 100, "Bloom did not spread impulse");
      auto centroid = [&](const std::vector<float> &image) {
        double weighted = 0, total = 0;
        const unsigned width = std::max(size.width / 2, 1u);
        for (size_t i = 0; i < image.size(); ++i) {
          weighted += (i % width) * image[i];
          total += image[i];
        }
        return weighted / total;
      };
      pixels[(size.height / 2) * size.width + size.width / 2] = {0, 0, 0, 1};
      pixels[(size.height / 2) * size.width + 3 * size.width / 4] = {100, 100, 100, 1};
      hdr.upload(pixels);
      run(1);
      auto moved = readBloom(f, *r, size);
      require(centroid(moved) > centroid(impulse) + size.width / 32., "Bloom did not follow a moving highlight");
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{0, 0, 0, 1});
      pixels[(size.height / 2) * size.width] = {100, 100, 100, 1};
      hdr.upload(pixels);
      run(1);
      auto edgeImpulse = readBloom(f, *r, size);
      double edgeEnergy = 0;
      for (float v : edgeImpulse)
        edgeEnergy += v;
      require(edgeEnergy > 0 && edgeEnergy < energy && centroid(edgeImpulse) < centroid(impulse),
              "Screen-edge bloom failed black-border energy loss");
      const auto bloomFrames = r->statistics().bloomFrames;
      run(1, false, false);
      require(r->statistics().bloomFrames == bloomFrames, "Cached bloom recomputed");
      o.bloomRadius = .5;
      run(1, false, false);
      require(r->statistics().bloomFrames == bloomFrames + 1, "Spread edit did not invalidate bloom");
      std::fill(pixels.begin(), pixels.end(), std::array<float, 4>{1, 1, 1, 1});
      hdr.upload(pixels);
      run(1);
      auto flat = readBloom(f, *r, size);
      require(flat.front() < flat[flat.size() / 2 + size.width / 4], "Black border downsampling missing");
    }
    const float frozen = r->statistics().exposure;
    r->freeze();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    o.autoExposureTarget = .6f;
    run(1, false, false, -1);
    require(std::abs(r->statistics().exposure - frozen) < .001f,
            "Loading time leaked into resumed exposure adaptation");
    auto shared = r->state();
    float before = r->statistics().exposure;
    auto replacement = f.renderer(size, true, shared);
    replacement->selectFrame(0);
    f.begin();
    replacement->begin(f.cmd);
    const VkClearColorValue white{{1, 1, 1, 1}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(f.cmd, replacement->materialInput().image, VK_IMAGE_LAYOUT_GENERAL, &white, 1, &range);
    barrier(f.cmd);
    o.autoExposureTarget = .1;
    replacement->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {1, epoch}, true, false, 0);
    f.end();
    replacement->selectFrame(0);
    require(std::abs(replacement->statistics().exposure - before) < .001f, "Replacement discarded GPU exposure state");
    auto fallback = f.renderer({1, 1}, false, shared, false);
    fallback->selectFrame(0);
    f.begin();
    fallback->begin(f.cmd);
    fallback->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {1, ++epoch}, false, false, 0);
    f.end();
    fallback->selectFrame(0);
    require(std::abs(fallback->statistics().exposure - before) < .001f, "Resize fallback discarded shared exposure");
    replacement->selectFrame(0);
    f.begin();
    replacement->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {1, epoch}, false, false, 0);
    f.end();
    replacement->selectFrame(0);
    require(std::abs(replacement->statistics().exposure - replacement->statistics().target) < .001f,
            "Resize fallback consumed camera reset before a guide was ready");
    std::printf("%ux%u passed; %.3f ms; %llu bytes\n", size.width, size.height, r->statistics().milliseconds,
                (unsigned long long)r->statistics().memoryBytes);
  }
  double footprint[3]{};
  unsigned resolution = 0;
  for (VkExtent2D size : {VkExtent2D{1920, 1080}, VkExtent2D{2560, 1440}, VkExtent2D{3840, 2160}}) {
    auto r = f.renderer(size);
    Texture hdr(f, size);
    TraceOptions o;
    std::vector<std::array<float, 4>> pixels(size.width * size.height, {0, 0, 0, 1});
    pixels[(size.height / 2) * size.width + size.width / 2] = {16384, 16384, 16384, 1};
    hdr.upload(pixels);
    auto run = [&](bool changed) {
      r->selectFrame(0);
      f.begin();
      r->begin(f.cmd);
      const VkClearColorValue white{{1, 1, 1, 1}};
      const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(f.cmd, r->materialInput().image, VK_IMAGE_LAYOUT_GENERAL, &white, 1, &range);
      barrier(f.cmd);
      r->record(f.cmd, {hdr.image, hdr.view}, postfx::settings(o), {2, 0}, changed, false, 1.f / 60);
      f.end();
      r->selectFrame(0);
    };
    run(true);
    auto result = readBloom(f, *r, size);
    double energy = 0, moment = 0;
    unsigned w = size.width / 2, h = size.height / 2;
    for (unsigned y = 0; y < h; ++y)
      for (unsigned x = 0; x < w; ++x) {
        double value = result[y * w + x];
        double dx = (x + .5 - w * .5) / h, dy = (y + .5 - h * .5) / h;
        energy += value;
        moment += value * (dx * dx + dy * dy);
      }
    footprint[resolution++] = std::sqrt(moment / energy);
    double enabled = 0, disabled = 0, cached = 0;
    for (unsigned i = 0; i < 30; ++i) {
      run(true);
      enabled += r->statistics().milliseconds;
    }
    for (unsigned i = 0; i < 30; ++i) {
      run(false);
      cached += r->statistics().milliseconds;
    }
    // Convolution bloom on top: each frame (changed), and its kernel cached.
    double convolution[3]{};
    o.convolutionBloom = true;
    for (uint32_t quality = 0; quality < 3; ++quality) {
      o.convolutionQuality = quality;
      run(true); // the kernel, and the pipelines on first use
      for (unsigned i = 0; i < 30; ++i) {
        run(true);
        convolution[quality] += r->statistics().milliseconds;
      }
    }
    o.convolutionBloom = false;
    // Lens flares in its place, of one light and of four, so bright that every ghost is drawn.
    for (const uint32_t lights : {1u, 4u}) {
      for (uint32_t i = 0; i < lights; ++i)
        for (uint32_t y = 0; y < 8; ++y)
          for (uint32_t x = 0; x < 8; ++x)
            pixels[(size.height * (2 + i) / 8 + y) * size.width + size.width * (1 + 2 * i) / 10 + x] = {30000, 27000,
                                                                                                        24000, 1};
      hdr.upload(pixels);
      double flares = 0;
      o.lensFlare = true;
      o.lensFlareIntensity = 1000;
      for (unsigned i = 0; i < 60 || !r->statistics().lensFlareFrames; ++i) {
        run(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      for (unsigned i = 0; i < 30; ++i) {
        run(true);
        flares += r->statistics().milliseconds;
      }
      std::printf("BENCH %ux%u lens flares, %u lights: %.4fms\n", size.width, size.height, lights, flares / 30);
    }
    o.lensFlare = false;
    o.autoExposure = o.bloom = false;
    for (unsigned i = 0; i < 30; ++i) {
      run(false);
      disabled += r->statistics().milliseconds;
    }
    std::printf("BENCH %ux%u enabled=%.4fms cached=%.4fms disabled=%.4fms convolution512=%.4fms "
                "convolution1024=%.4fms convolution2048=%.4fms memory=%llu footprint=%.6f\n",
                size.width, size.height, enabled / 30, cached / 30, disabled / 30, convolution[0] / 30,
                convolution[1] / 30, convolution[2] / 30, (unsigned long long)r->statistics().memoryBytes,
                footprint[resolution - 1]);
  }
  require(std::abs(footprint[0] / footprint[2] - 1) < .2, "Bloom normalized footprint changed with resolution");
  std::puts("Deterministic GPU post-processing tests passed");
}
