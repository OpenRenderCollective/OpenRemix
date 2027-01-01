// The light cells' lamp lists (pathtrace/shaders/regir.glsl), the shader
// itself on any Vulkan device, a processor's too (VK_DRIVER_FILES of lavapipe):
// the chances of every list add up, no lit lamp is without one, and the light
// drawn is the light there, for the cases that are hard for a grid.
#include "light_cells_shaders/embedded.h"
#include "scene/light_grid.h"
#include <vulkan/vulkan.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <vector>
#define CHECK(x)                                                                                                       \
  do {                                                                                                                 \
    if (!(x)) {                                                                                                        \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                     \
      std::exit(1);                                                                                                    \
    }                                                                                                                  \
  } while (0)
using namespace remix::scene;
namespace {
  constexpr uint32_t capacity = 1024, slots = 128, lamps = 112, groups = 32, points = 8;
  struct Frame {
    float eye[4] = {};
    uint32_t config[4] = {}, regirConfig[4] = {};
    uint64_t lightNodes = 0, regirRead = 0, regirWrite = 0, regirSlots = 0;
    uint32_t grid[2] = {}, mode = 0, picks = 0;
    uint64_t points = 0, results = 0;
  };
  static_assert(sizeof(Frame) == 112);
  struct Buffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *data = nullptr;
    uint64_t address = 0;
    size_t size = 0;
  };
  struct Gpu {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    uint32_t family = 0;
    bool create() {
      const VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
      const VkInstanceCreateInfo info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
      if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS)
        return false;
      uint32_t count = 1;
      vkEnumeratePhysicalDevices(instance, &count, &physical);
      if (!count)
        return false;
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical, &properties);
      std::printf("on %s\n", properties.deviceName);
      std::vector<VkQueueFamilyProperties> families(16);
      count = 16;
      vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
      while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
        ++family;
      const float priority = 1;
      const VkDeviceQueueCreateInfo queueInfo{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                              .queueFamilyIndex = family,
                                              .queueCount = 1,
                                              .pQueuePriorities = &priority};
      VkPhysicalDeviceVulkan12Features features{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                .bufferDeviceAddress = VK_TRUE};
      const VkPhysicalDeviceFeatures2 core{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                           .pNext = &features,
                                           .features = {.shaderInt64 = VK_TRUE}};
      const VkDeviceCreateInfo deviceInfo{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                          .pNext = &core,
                                          .queueCreateInfoCount = 1,
                                          .pQueueCreateInfos = &queueInfo};
      if (vkCreateDevice(physical, &deviceInfo, nullptr, &device) != VK_SUCCESS)
        return false;
      vkGetDeviceQueue(device, family, 0, &queue);
      const VkCommandPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                             .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                             .queueFamilyIndex = family};
      CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool) == VK_SUCCESS);
      const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                 .commandPool = pool,
                                                 .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                 .commandBufferCount = 1};
      CHECK(vkAllocateCommandBuffers(device, &allocate, &command) == VK_SUCCESS);
      const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Frame)};
      const VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                  .pushConstantRangeCount = 1,
                                                  .pPushConstantRanges = &range};
      CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout) == VK_SUCCESS);
      const VkShaderModuleCreateInfo code{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                          .codeSize = sizeof(remix::trace::test::light_cells::queryShader),
                                          .pCode = remix::trace::test::light_cells::queryShader};
      VkShaderModule module{};
      CHECK(vkCreateShaderModule(device, &code, nullptr, &module) == VK_SUCCESS);
      const VkComputePipelineCreateInfo compute{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                                .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                          .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                          .module = module,
                                                          .pName = "main"},
                                                .layout = layout};
      CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compute, nullptr, &pipeline) == VK_SUCCESS);
      vkDestroyShaderModule(device, module, nullptr);
      return true;
    }
    Buffer buffer(size_t size) {
      Buffer out;
      out.size = size;
      const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = size,
                                    .usage =
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
      CHECK(vkCreateBuffer(device, &info, nullptr, &out.handle) == VK_SUCCESS);
      VkMemoryRequirements needs;
      vkGetBufferMemoryRequirements(device, out.handle, &needs);
      VkPhysicalDeviceMemoryProperties types;
      vkGetPhysicalDeviceMemoryProperties(physical, &types);
      const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      uint32_t type = 0;
      while (!(needs.memoryTypeBits >> type & 1) || (types.memoryTypes[type].propertyFlags & wanted) != wanted)
        ++type;
      const VkMemoryAllocateFlagsInfo flags{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      const VkMemoryAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                          .pNext = &flags,
                                          .allocationSize = needs.size,
                                          .memoryTypeIndex = type};
      CHECK(vkAllocateMemory(device, &allocate, nullptr, &out.memory) == VK_SUCCESS);
      CHECK(vkBindBufferMemory(device, out.handle, out.memory, 0) == VK_SUCCESS);
      CHECK(vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.data) == VK_SUCCESS);
      std::memset(out.data, 0, size);
      const VkBufferDeviceAddressInfo address{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                              .buffer = out.handle};
      out.address = vkGetBufferDeviceAddress(device, &address);
      return out;
    }
    void destroy(Buffer &b) {
      vkDestroyBuffer(device, b.handle, nullptr);
      vkFreeMemory(device, b.memory, nullptr);
      b = {};
    }
    void run(const Frame &frame, uint32_t x, uint32_t y) {
      const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      vkBeginCommandBuffer(command, &begin);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(frame), &frame);
      vkCmdDispatch(command, x, y, 1);
      vkEndCommandBuffer(command);
      const VkSubmitInfo submit{
          .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
      CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
      CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
    }
  };
  using Vector = std::array<float, 3>;
  struct Point {
    Vector p, n, lo = {1, 1, 1}, hi = {0, 0, 0}; // the box in between; none
  };
  LightNode lamp(Vector at, float power, float radius = .08f) {
    LightNode n;
    for (int c = 0; c < 3; ++c) {
      n.minimumPower[c] = at[c] - radius;
      n.maximum[c] = at[c] + radius;
    }
    n.minimumPower[3] = power;
    n.maximum[3] = radius * radius;
    n.links[3] = 1;
    return n;
  }
  struct Scene {
    const char *name;
    std::vector<LightNode> nodes;
    std::vector<Point> at;
    float cellsPerUnit = 1 / 1.05f;
    float error = .02f, noise = .05f; // of a place's light: allowed error, and deviation of the measured mean
    // The lamps of a frame; true: the leaves moved, `moved` says where to.
    std::function<bool(uint32_t frame, std::vector<LightNode> &nodes, std::vector<uint32_t> &moved)> change;
  };
  // Every list: whole chances, each lamp once, all of them lit. lit: the lit
  // lamps there are (0: not looked at).
  uint32_t checkLists(const uint32_t *table, const uint32_t *lists, const std::vector<LightNode> &nodes, uint32_t lit) {
    uint32_t cells = 0;
    for (uint32_t c = 0; c < capacity; ++c) {
      const uint32_t *entry = table + c * 4, *list = lists + c * 3 * slots;
      if (!entry[3] || !(entry[2] >> 31))
        continue;
      ++cells;
      const uint32_t total = list[slots - 1];
      std::set<uint32_t> in;
      double sum = 0;
      for (uint32_t s = 0; s < slots; ++s) {
        const uint32_t before = s ? list[s - 1] : 0, leaf = list[slots + s] & 0xffffff;
        CHECK(list[s] >= before);
        sum += double(list[s] - before) / total;
        if (list[s] == before)
          continue;
        CHECK(leaf < nodes.size() && nodes[leaf].links[3] == 1 && nodes[leaf].minimumPower[3] > 0);
        CHECK(list[slots + s] >> 24 >= 25); // at least a tenth arrives
        if (s < lamps)
          CHECK(in.insert(leaf).second);
        else
          CHECK(!in.contains(leaf) && std::bit_cast<float>(list[2 * slots + s]) > 0);
      }
      CHECK(total > 0 && total < 1u << 24 && std::abs(sum - 1) < 1e-9);
      // All lamps listed, or slots for the others.
      CHECK(!lit || in.size() == lit || list[slots - 1] > list[lamps - 1]);
    }
    return cells;
  }
  void run(Gpu &gpu, Scene scene) {
    std::vector<Buffer> old;
    Buffer table = gpu.buffer(capacity * 20 + 16), lists = gpu.buffer(capacity * slots * 12),
           results = gpu.buffer(size_t(points) * groups * 64 * 16), at = gpu.buffer(points * 64);
    CHECK(scene.at.size() <= points);
    const uint32_t count = uint32_t(scene.at.size());
    auto *place = static_cast<float *>(at.data);
    for (uint32_t i = 0; i < count; ++i)
      for (int c = 0; c < 3; ++c) {
        place[i * 16 + c] = scene.at[i].p[c];
        place[i * 16 + 4 + c] = scene.at[i].n[c];
        place[i * 16 + 8 + c] = scene.at[i].lo[c];
        place[i * 16 + 12 + c] = scene.at[i].hi[c];
      }
    LightGrid grid;
    Buffer nodes, words, moved;
    double sum[2][points] = {}, truth[2][points] = {}, square[2][points] = {}, within[2][points] = {}, black[2] = {},
           picks[2] = {};
    double early = 0, earlyPicks = 0;
    uint32_t frames = 0, without = 0, cells = 0;
    constexpr uint32_t last = 200;
    for (uint32_t f = 0; f <= last; ++f) {
      std::vector<uint32_t> places;
      const bool rebuilt = scene.change && scene.change(f, scene.nodes, places);
      if (f == 0 || scene.change) {
        if (f) {
          gpu.destroy(nodes);
          gpu.destroy(words);
        }
        CHECK(grid.build(scene.nodes, 1 / (1.05f * scene.cellsPerUnit)));
        nodes = gpu.buffer(scene.nodes.size() * sizeof(LightNode));
        std::memcpy(nodes.data, scene.nodes.data(), nodes.size);
        words = gpu.buffer(grid.words().size() * 4);
        std::memcpy(words.data, grid.words().data(), words.size);
      }
      if (rebuilt) {
        places.insert(places.begin(), uint32_t(places.size()));
        moved = gpu.buffer(places.size() * 4);
        std::memcpy(moved.data, places.data(), moved.size);
      }
      Frame frame;
      std::copy_n(scene.at[0].p.data(), 3, frame.eye);
      frame.eye[0] += 3 / scene.cellsPerUnit;
      frame.config[2] = 1000 + f;
      frame.regirConfig[0] = capacity;
      frame.regirConfig[1] = slots;
      frame.regirConfig[2] = std::bit_cast<uint32_t>(scene.cellsPerUnit);
      frame.regirConfig[3] = 1 | 2 | 4 << 8;
      frame.lightNodes = nodes.address;
      frame.regirRead = table.address;
      frame.regirWrite = rebuilt ? moved.address : 0;
      frame.regirSlots = lists.address;
      frame.grid[0] = uint32_t(words.address);
      frame.grid[1] = uint32_t(words.address >> 32);
      frame.points = at.address;
      frame.results = results.address;
      gpu.run(frame, capacity, 1);
      uint32_t lit = 0;
      for (const auto &n : scene.nodes)
        lit += n.minimumPower[3] > 0 && n.links[3] == 1;
      cells = checkLists(static_cast<uint32_t *>(table.data), static_cast<uint32_t *>(lists.data), scene.nodes,
                         f == last ? lit : 0);
      const auto *result = static_cast<const float *>(results.data);
      double here[points] = {};
      if (f == 0 || scene.change) {
        frame.mode = 3;
        gpu.run(frame, groups, count);
        for (uint32_t i = 0; i < count; ++i)
          for (uint32_t k = 0; k < groups * 64; ++k)
            here[i] += result[(i * groups * 64 + k) * 4];
        for (uint32_t i = 0; i < count; ++i)
          truth[1][i] = here[i];
      }
      for (uint32_t kind = 0; kind < 2; ++kind) {
        frame.mode = 1 + kind;
        gpu.run(frame, groups, count);
        for (uint32_t i = 0; i < count; ++i) {
          double mean = 0, squares = 0;
          uint32_t n = 0;
          for (uint32_t k = 0; k < groups * 64; ++k) {
            const float *r = result + (i * groups * 64 + k) * 4;
            CHECK(std::isfinite(r[0]));
            if (r[3] > 0)
              continue;
            mean += r[0];
            squares += double(r[0]) * r[0];
            ++n;
            if (f >= last / 2) {
              black[kind] += r[1];
              picks[kind] += r[2];
            } else if (f < 3) {
              early += r[1];
              earlyPicks += r[2];
            }
          }
          // The first frames have no lists; later ones nearly always.
          if (f >= 3)
            without += groups * 64 - n;
          if (f >= 3 && n && truth[1][i] > 0) {
            const double e = mean / n / truth[1][i];
            sum[kind][i] += e;
            square[kind][i] += e * e;
            within[kind][i] += (squares / n / (truth[1][i] * truth[1][i]) - e * e) / n;
          }
        }
      }
      if (rebuilt)
        gpu.destroy(moved);
      frames += f >= 3;
    }
    std::printf("%s: %u cells;", scene.name, cells);
    bool good = true;
    for (uint32_t kind = 0; kind < 2; ++kind)
      for (uint32_t i = 0; i < count; ++i) {
        const double mean = sum[kind][i] / frames,
                     deviation = std::sqrt(std::max(0., square[kind][i] / frames - mean * mean) / frames);
        std::printf("%s %.4f+-%.4f", i ? "" : kind ? " | weighed" : " one pick", mean, deviation);
        // What all picks of a frame are wrong by together: a patch that flickers.
        const double shared = std::sqrt(std::max(0., deviation * deviation * frames - within[kind][i] / frames));
        if (kind)
          std::printf(" (%.1f %%)", 100 * shared);
        if (truth[1][i] > 0)
          good = good && std::abs(mean - 1) <= std::max(double(scene.error), 4 * deviation) && deviation < scene.noise;
      }
    std::printf(" | black %.1f %% -> %.1f %%\n", earlyPicks ? 100 * early / earlyPicks : 0,
                picks[1] ? 100 * black[1] / picks[1] : 0);
    CHECK(good);
    CHECK(without < frames * count * groups * 64 * 2 / 50);
    for (Buffer *b : {&table, &lists, &results, &at, &nodes, &words})
      gpu.destroy(*b);
  }
} // namespace
int main() {
  Gpu gpu;
  if (!gpu.create()) {
    std::puts("no Vulkan 1.2 device with buffer addresses");
    return 77;
  }
  std::mt19937 random(5);
  const auto in = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(random); };
  // A tunnel's lamps in rows, more outside behind its walls.
  const auto tunnel = [&](float x0, float scale) {
    std::vector<LightNode> n;
    for (int i = 0; i < 80; ++i)
      for (const float y : {3.5f, 10.5f})
        for (int k = 0; k < 3; ++k)
          n.push_back(lamp({x0 + (i * 5 + k * .2f) * scale, y * scale, 5.7f * scale}, 2.8f, .08f * scale));
    while (n.size() < 914)
      n.push_back(lamp({x0 + in(0, 400) * scale, (n.size() & 1 ? -6.f : 20.f) * scale, 4 * scale}, 2.8f, .08f * scale));
    return n;
  };
  const auto walls = [&](float x0, float scale) {
    // A floor, both sides of one thin wall (.1 m), the ceiling right at a lamp;
    // and a beam that shadows part of the lamps.
    std::vector<Point> p{{{x0 + 200, 7, 0}, {0, 0, 1}},
                         {{x0 + 201, .0f, 3}, {0, 1, 0}, {x0 + 150, .5f, 4.5f}, {x0 + 260, .6f, 7}},
                         {{x0 + 201, -.1f, 3}, {0, -1, 0}, {x0 - 900, -.08f, -9}, {x0 + 900, -.02f, 99}},
                         {{x0 + 200, 3.5f, 5.99f}, {0, 0, -1}},
                         {{x0 + 180, 12, .0f}, {.6f, .3f, .742f}, {x0 + 183, 8, 2}, {x0 + 190, 14, 3}}};
    for (auto &q : p)
      for (auto *v : {&q.p, &q.lo, &q.hi})
        for (int c = 0; c < 3; ++c)
          (*v)[c] = c == 0 ? x0 + ((*v)[c] - x0) * scale : (*v)[c] * scale;
    return p;
  };
  run(gpu, {"tunnel, 914 lamps", tunnel(0, 1), walls(0, 1)});
  run(gpu, {"the same 8 km from zero", tunnel(8000, 1), walls(8000, 1)});
  run(gpu, {"tiny: a hundredth of the size, cells with it", tunnel(0, .01f), walls(0, .01f), 100 / 1.05f});
  // Far too large cells (a wrong scene scale): noisy, and still right.
  run(gpu, {"tiny, cells of a metre", tunnel(0, .01f), walls(0, .01f), 1 / 1.05f, .02f, .2f});
  run(gpu, {"huge: thirty times the size", tunnel(0, 30), walls(0, 30)});
  {
    Scene s{"three lamps", {}, walls(0, 1)};
    for (int i = 0; i < 3; ++i)
      s.nodes.push_back(lamp({198.f + i * 3, 5, 5}, 1));
    run(gpu, s);
  }
  {
    Scene s{"60000 lamps", {}, walls(0, 1)};
    for (int i = 0; i < 60000; ++i)
      s.nodes.push_back(lamp({in(0, 400), in(-60, 70), in(1, 5.5f)}, in(.01f, 1)));
    run(gpu, s);
  }
  {
    Scene s{"one bright lamp 2 km off", tunnel(0, 1), walls(0, 1)};
    s.nodes.push_back(lamp({2200, 300, 400}, 3e6f, 1));
    run(gpu, s);
  }
  {
    Scene s{"fast lamps (50 m/s), a third blinking", tunnel(0, 1), walls(0, 1)};
    for (int i = 0; i < 40; ++i)
      s.nodes.push_back(lamp({100.f + i * 5, 6, .7f}, 3));
    s.change = [](uint32_t f, std::vector<LightNode> &n, std::vector<uint32_t> &) {
      for (size_t i = 914; i < n.size(); ++i) {
        const float x = 100 + std::fmod((i - 914) * 5 + f * .83f, 200.f);
        n[i] = lamp({x, 6, .7f}, 3);
      }
      for (size_t i = 0; i < 914; i += 3)
        n[i].minimumPower[3] = (f / 7 + i) % 2 ? 2.8f : 0.f;
      return false;
    };
    run(gpu, s);
  }
  {
    // The hierarchy built anew every tenth frame: the leaves in other places,
    // some pairs in one.
    Scene s{"leaves that move", tunnel(0, 1), walls(0, 1)};
    s.change = [&](uint32_t f, std::vector<LightNode> &n, std::vector<uint32_t> &moved) {
      if (!f || f % 10)
        return false;
      std::vector<uint32_t> to(n.size());
      for (uint32_t i = 0; i < to.size(); ++i)
        to[i] = i;
      std::shuffle(to.begin(), to.end(), random);
      const auto before = n;
      for (uint32_t i = 0; i < to.size(); ++i)
        n[to[i]] = before[i];
      moved.resize(to.size());
      for (uint32_t i = 0; i < to.size(); ++i)
        moved[i] = i % 50 ? to[i] + 1 : i % 100 ? 0 : to[i + 1] + 1;
      return true;
    };
    run(gpu, s);
  }
  std::puts("light cells: ok");
}
