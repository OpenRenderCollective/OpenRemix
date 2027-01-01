#include "postfx/remixfx.h"
#include "platform/gpu_frames.h"
#include "platform/gpu_timers.h"
#include "platform/utf8_path.h"
#include "postfx/remixfx_manifest.h"
#include "postfx/remixfx_module.h"
#include "postfx/shaders/embedded.h"
#include "runtime/pipelines.h"
#include "scene/images.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace remix::postfx {
  namespace {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    void barrier(VkCommandBuffer command) {
      const VkMemoryBarrier memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                           &memory, 0, nullptr, 0, nullptr);
    }
    constexpr VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    void transition(VkCommandBuffer command, VkImage image, VkImageLayout from, VkImageLayout to) {
      const VkImageMemoryBarrier change{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                                        .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                                        .oldLayout = from,
                                        .newLayout = to,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .image = image,
                                        .subresourceRange = colorRange};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &change);
    }
    void copyImage(VkCommandBuffer command, VkImage from, VkImageLayout fromLayout, VkImage to, VkImageLayout toLayout,
                   VkExtent2D size) {
      const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .extent = {size.width, size.height, 1}};
      vkCmdCopyImage(command, from, fromLayout, to, toLayout, 1, &copy);
    }
    bool same(VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; }
    bool listed(const std::vector<uint32_t> &list, uint32_t value) {
      return std::find(list.begin(), list.end(), value) != list.end();
    }

    // Images stay in the GENERAL layout from their first use.
    struct Image {
      VkDevice device{};
      VkImage handle{};
      VkImageView view{}, arrayView{};
      VkDeviceMemory memory{};
      VkExtent2D size{};
      ~Image() {
        if (arrayView)
          vkDestroyImageView(device, arrayView, nullptr);
        if (view)
          vkDestroyImageView(device, view, nullptr);
        if (handle)
          vkDestroyImage(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    struct Buffer {
      VkDevice device{};
      VkBuffer handle{};
      VkDeviceMemory memory{};
      uint8_t *data = nullptr;
      ~Buffer() {
        if (handle)
          vkDestroyBuffer(device, handle, nullptr);
        if (memory)
          vkFreeMemory(device, memory, nullptr);
      }
    };
    struct Pool {
      VkDevice device{};
      VkDescriptorPool handle{};
      ~Pool() {
        if (handle)
          vkDestroyDescriptorPool(device, handle, nullptr);
      }
    };

    VkFormat formatOf(RtxExternalEffectTextureFormat format) {
      using F = RtxExternalEffectTextureFormat;
      switch (format) {
      case F::R8:
        return VK_FORMAT_R8_UNORM;
      case F::RG8:
        return VK_FORMAT_R8G8_UNORM;
      case F::RGBA8:
        return VK_FORMAT_R8G8B8A8_UNORM;
      case F::R16F:
        return VK_FORMAT_R16_SFLOAT;
      case F::RG16F:
        return VK_FORMAT_R16G16_SFLOAT;
      case F::RGBA16F:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
      case F::R32F:
        return VK_FORMAT_R32_SFLOAT;
      case F::RG32F:
        return VK_FORMAT_R32G32_SFLOAT;
      case F::RGBA32F:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
      case F::R32U:
        return VK_FORMAT_R32_UINT;
      case F::RG32U:
        return VK_FORMAT_R32G32_UINT;
      case F::RGBA32U:
        return VK_FORMAT_R32G32B32A32_UINT;
      case F::R11G11B10F:
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
      }
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    }
    VkDescriptorType descriptorOf(RemixFxDescriptor type) {
      switch (type) {
      case RemixFxDescriptor::Sampler:
        return VK_DESCRIPTOR_TYPE_SAMPLER;
      case RemixFxDescriptor::SampledImage:
        return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      case RemixFxDescriptor::CombinedImageSampler:
        return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      case RemixFxDescriptor::StorageImage:
        return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      case RemixFxDescriptor::StorageBuffer:
        return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      default:
        return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      }
    }

    // One slot of an effect's buffer: the frame's values, the settings, and
    // zeros for the distortion volumes. 256 satisfies every offset alignment.
    constexpr VkDeviceSize parameterOffset = 1536, volumeOffset = parameterOffset + 4352, volumeBytes = 256,
                           slotStride = volumeOffset + volumeBytes;
    static_assert(sizeof(remixfx::FrameData) <= parameterOffset &&
                  sizeof(remixfx::ParameterData) <= volumeOffset - parameterOffset);

    struct FilePicture {
      uint32_t width = 0, height = 0;
      VkFormat format = VK_FORMAT_UNDEFINED;
      std::vector<uint8_t> bytes;
    };
    struct Pass {
      std::vector<uint32_t> code;
      RemixFxModule module;
      std::vector<RemixFxSlot> slots;
      VkDescriptorSetLayout setLayout{};
      VkPipelineLayout layout{};
      VkPipeline pipeline{};
      VkDescriptorSet sets[gpuFrameCount]{};
    };
    struct Effect {
      RtxExternalEffectManifest manifest;
      std::vector<Pass> passes;
      std::vector<FilePicture> pictures; // by texture, until they are uploaded
      bool enabled = false, failed = false, historyInvalid = true, settled = false;
      bool skipped = false; // this frame, in its stage (skipAtZero)
      std::string message;
      std::vector<float> values;
      std::vector<uint8_t> followed; // by parameter: a game value drives it
      float milliseconds = 0;

      VkDevice device{};
      VkExtent2D output{}; // what the textures were made for
      std::vector<std::shared_ptr<Image>> textures;
      std::shared_ptr<Pool> pool;
      std::shared_ptr<Buffer> uniforms;
      bool ready() const {
        return !failed && std::all_of(passes.begin(), passes.end(), [](const Pass &p) { return p.pipeline; });
      }
      RemixFx::Stage stage() const {
        return manifest.domain == RtxExternalEffectDomain::HDR ? RemixFx::Stage::Hdr : RemixFx::Stage::Display;
      }
      ~Effect() {
        for (auto &pass : passes) {
          if (pass.pipeline)
            pipeline::destroyPipeline(device, pass.pipeline, nullptr);
          if (pass.layout)
            pipeline::destroyPipelineLayout(device, pass.layout, nullptr);
          if (pass.setLayout)
            pipeline::destroyDescriptorSetLayout(device, pass.setLayout, nullptr);
        }
      }
    };
    using Effects = std::vector<std::shared_ptr<Effect>>;

    // What the device offers a compiled shader.
    struct Support {
      uint32_t spirv = 0x10000;
      bool formatless = false, extendedFormats = false;
      VkSubgroupFeatureFlags groups = 0;
      uint32_t maxImage = 4096, maxGroupSize[3] = {128, 128, 64}, maxInvocations = 128;
      std::string missing(const RemixFxModule &module) const {
        if (module.version > spirv)
          return "it was compiled for a newer Vulkan version than this graphics card's";
        for (const uint32_t capability : module.capabilities)
          switch (capability) {
          case 0:  // Matrix
          case 1:  // Shader
          case 43: // Sampled1D
          case 44: // Image1D
          case 50: // ImageQuery
            break;
          case 49: // StorageImageExtendedFormats
            if (!extendedFormats)
              return "the graphics card does not support its image formats";
            break;
          case 55: // StorageImageReadWithoutFormat
          case 56: // StorageImageWriteWithoutFormat
            if (!formatless)
              return "the graphics card does not support images without a declared format";
            break;
          case 61: // GroupNonUniform
          case 62: // ... Vote
          case 63: // ... Arithmetic
          case 64: // ... Ballot
          case 65: // ... Shuffle
          case 66: // ... ShuffleRelative
          case 67: // ... Clustered
          case 68: // ... Quad
            if (!(groups & (1u << (capability - 61))))
              return "the graphics card does not support its wave operations";
            break;
          default:
            // Among them 64-bit, 16-bit and 8-bit numbers and gather with offsets.
            return "it needs SPIR-V capability " + std::to_string(capability) + ", which RemixFX does not offer here";
          }
        uint64_t invocations = 1;
        for (int i = 0; i < 3; ++i) {
          invocations *= module.localSize[i];
          if (module.localSize[i] > maxGroupSize[i])
            invocations = UINT32_MAX;
        }
        if (invocations > maxInvocations)
          return "its workgroup is too large for the graphics card";
        return {};
      }
    };

    std::string shown(const fs::path &path) {
      const auto text = path.u8string();
      return std::string(text.begin(), text.end());
    }

    // The folder's effects, read on a thread of their own.
    struct Loading {
      fs::path folder;
      Support support;
      RemixFx::Log log;
      Effects effects;
      bool found = false;
      std::atomic<bool> done{false}, cancelled{false};
      std::thread thread;
      ~Loading() {
        cancelled = true;
        if (thread.joinable())
          thread.join();
      }

      FilePicture picture(const fs::path &path, bool srgb) const {
        auto pixels = scene::loadTexture(path);
        if (pixels.compressed)
          pixels = scene::decodeCompressed(pixels);
        FilePicture out{.width = pixels.width, .height = pixels.height};
        if (!pixels.hdrMips.empty()) {
          out.format = VK_FORMAT_R32G32B32A32_SFLOAT;
          const auto *data = reinterpret_cast<const uint8_t *>(pixels.hdrMips[0].data());
          out.bytes.assign(data, data + pixels.hdrMips[0].size() * sizeof(float));
        } else if (!pixels.mips.empty()) {
          out.format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
          out.bytes = std::move(pixels.mips[0]);
        }
        const size_t texel = out.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : 4;
        if (!out.width || !out.height || out.bytes.size() < size_t(out.width) * out.height * texel)
          throw REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
        return out;
      }
      // The reason it cannot run, or empty.
      std::string load(const fs::path &file, const std::string &fileId, Effect &effect) const {
        std::string error;
        auto &manifest = effect.manifest;
        manifest.id = manifest.name = fileId;
        {
          std::ifstream source(file);
          if (!source)
            return "the file cannot be read";
          RtxExternalEffectManifest parsed;
          if (!parseRtxExternalEffectManifest(source, fileId, parsed, error))
            return error;
          manifest = std::move(parsed);
        }
        for (const auto &warning : manifest.warnings)
          log("RemixFX effect '" + manifest.id + "': " + warning);
        for (const auto &pass : manifest.passes) {
          auto &out = effect.passes.emplace_back();
          const auto name = remixFxShaderFileName(fileId, pass.entryPoint);
          std::ifstream binary(file.parent_path() / utf8Path(name), std::ios::binary);
          if (!binary)
            return "its compiled shader " + name + " is missing";
          const std::vector<char> bytes((std::istreambuf_iterator<char>(binary)), std::istreambuf_iterator<char>());
          if (bytes.empty() || bytes.size() % 4)
            return name + " is not a compiled shader";
          out.code.resize(bytes.size() / 4);
          std::memcpy(out.code.data(), bytes.data(), bytes.size());
          if (!reflectRemixFxModule(out.code, out.module, error) ||
              !checkRemixFxPass(manifest, pass, out.module, out.slots, error))
            return "pass '" + pass.id + "': " + error;
          if (error = support.missing(out.module); !error.empty())
            return "pass '" + pass.id + "': " + error;
        }
        effect.pictures.resize(manifest.textures.size());
        for (size_t i = 0; i < manifest.textures.size(); ++i) {
          const auto &texture = manifest.textures[i];
          if (texture.file.empty())
            continue;
          const auto path = (file.parent_path() / utf8Path(texture.file)).lexically_normal();
          try {
            effect.pictures[i] = picture(path, texture.srgb);
          } catch (...) {
            std::error_code none;
            return "the image " + shown(path) + (fs::exists(path, none) ? " cannot be read" : " is missing");
          }
          if (std::max(effect.pictures[i].width, effect.pictures[i].height) > support.maxImage)
            return "the image " + shown(path) + " is too large for the graphics card";
        }
        return {};
      }
      void run() {
        std::vector<fs::path> files;
        std::error_code error;
        found = fs::is_directory(folder, error);
        if (found) {
          fs::recursive_directory_iterator at(folder, fs::directory_options::skip_permission_denied, error), end;
          while (!error && at != end && !cancelled) {
            std::error_code unreadable;
            if (at->is_regular_file(unreadable) && !remixFxFileId(shown(at->path().filename())).empty())
              files.push_back(at->path());
            at.increment(error);
          }
        }
        std::sort(files.begin(), files.end());
        std::unordered_set<std::string> ids;
        for (const auto &file : files) {
          if (cancelled)
            return;
          auto effect = std::make_shared<Effect>();
          std::string reason;
          try {
            reason = load(file, remixFxFileId(shown(file.filename())), *effect);
          } catch (...) {
            reason = "it could not be read";
          }
          if (!ids.insert(effect->manifest.id).second)
            reason = "another effect already has this id";
          if (!reason.empty()) {
            effect->failed = true;
            effect->message = reason;
            effect->passes.clear();
            effect->pictures.clear();
            log("RemixFX effect '" + effect->manifest.id + "' is skipped: " + reason + " (" + shown(file) + ")");
          }
          effects.push_back(std::move(effect));
        }
      }
    };

    // The pictures the effects read and write in turn, at one size.
    struct Chain {
      std::shared_ptr<Image> images[2];
      VkExtent2D size{};
    };
    enum Helper : uint32_t { Open, Store, StoreWide, Show, ShowWide, HelperCount };
    constexpr uint32_t stageCount = 2;
  } // namespace

  struct RemixFx::Gpu {
    VkPhysicalDevice physical{};
    VkDevice device{};
    Log log;
    Support support;
    double period = 0; // milliseconds per timestamp tick; 0: no timestamps
    uint64_t timestampMask = 0;

    // Everything below, against the menu's and the host's threads.
    mutable std::mutex mutex;
    RemixFxSettings settings;
    bool settingsChanged = false;
    std::optional<fs::path> loadedFolder;
    bool folderFound = false;
    std::unique_ptr<Loading> loading;
    Effects effects;
    // RemixFx's own: the host sets values while a frame is recorded.
    std::mutex *gameMutex = nullptr;
    const std::unordered_map<std::string, std::string> *gameValues = nullptr;

    uint32_t slot = 0, frame = 0;
    Clock::time_point start = Clock::now(), last = start;
    float delta = 0;
    bool work[stageCount]{};
    std::string stageFailure[stageCount];

    VkSampler linear{}, nearest{}, repeating{};
    VkDescriptorSetLayout helperSet{};
    VkPipelineLayout helperLayout{};
    VkPipeline helpers[HelperCount]{};
    std::shared_ptr<Pool> helperPool;
    VkDescriptorSet helperSets[gpuFrameCount][stageCount][2]{};
    Chain chains[stageCount];
    // Display: the frame as it is stored, and the result on its way back.
    std::shared_ptr<Image> raw, encoded;
    VkFormat rawFormat{};
    // Scene inputs this renderer has no picture for, and the exposure.
    std::shared_ptr<Image> noColor, noInteger, noFocus, exposure;

    struct Retired {
      std::shared_ptr<void> object;
      uint32_t frames = 0;
    };
    std::vector<Retired> retired;

    static constexpr uint32_t timedEffects = 64;
    VkQueryPool queries[gpuFrameCount]{};
    std::vector<std::shared_ptr<Effect>> timed[gpuFrameCount];
    bool queriesReset = false;

    ~Gpu() {
      loading.reset();
      for (auto &list : timed)
        list.clear();
      effects.clear();
      retired.clear();
      if (!device)
        return;
      for (auto pool : queries)
        if (pool)
          vkDestroyQueryPool(device, pool, nullptr);
      for (auto pipeline : helpers)
        if (pipeline)
          pipeline::destroyPipeline(device, pipeline, nullptr);
      if (helperLayout)
        pipeline::destroyPipelineLayout(device, helperLayout, nullptr);
      if (helperSet)
        pipeline::destroyDescriptorSetLayout(device, helperSet, nullptr);
      for (auto sampler : {linear, nearest, repeating})
        if (sampler)
          pipeline::destroySampler(device, sampler, nullptr);
    }

    template <class T> void retire(std::shared_ptr<T> &object) {
      if (object)
        retired.push_back({std::move(object)});
      object.reset();
    }
    void fail(Effect &effect, const std::string &reason) {
      effect.failed = true;
      effect.message = reason;
      log("RemixFX effect '" + effect.manifest.id + "' stops: " + reason);
    }

    VkDeviceMemory allocate(const VkMemoryRequirements &requirements, VkMemoryPropertyFlags wanted) {
      VkPhysicalDeviceMemoryProperties memory;
      vkGetPhysicalDeviceMemoryProperties(physical, &memory);
      for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(requirements.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & wanted) != wanted)
          continue;
        const VkMemoryAllocateInfo info{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = i};
        VkDeviceMemory out{};
        check(vkAllocateMemory(device, &info, nullptr, &out));
        return out;
      }
      throw VK_ERROR_FEATURE_NOT_PRESENT;
    }
    std::shared_ptr<Image> image(VkFormat format, VkExtent2D size, VkImageUsageFlags usage, bool line = false,
                                 bool array = false) {
      auto out = std::make_shared<Image>();
      out->device = device;
      out->size = size;
      const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .imageType = line ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                                   .format = format,
                                   .extent = {size.width, size.height, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = usage};
      check(vkCreateImage(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetImageMemoryRequirements(device, out->handle, &requirements);
      out->memory = allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      check(vkBindImageMemory(device, out->handle, out->memory, 0));
      VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                 .image = out->handle,
                                 .viewType = line ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D,
                                 .format = format,
                                 .subresourceRange = colorRange};
      check(vkCreateImageView(device, &view, nullptr, &out->view));
      if (array) {
        view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        check(vkCreateImageView(device, &view, nullptr, &out->arrayView));
      }
      return out;
    }
    // Needs TRANSFER_DST usage. Barriers around it are the caller's.
    static void clear(VkCommandBuffer command, const Image &image, float value = 0) {
      const VkClearColorValue color{.float32 = {value, value, value, value}};
      vkCmdClearColorImage(command, image.handle, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &colorRange);
    }
    std::shared_ptr<Image> clearedImage(VkCommandBuffer command, VkFormat format, VkExtent2D size, bool line = false,
                                        bool array = false) {
      auto out =
          image(format, size, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                line, array);
      transition(command, out->handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      clear(command, *out);
      return out;
    }
    std::shared_ptr<Buffer> buffer(VkDeviceSize bytes, VkBufferUsageFlags usage) {
      auto out = std::make_shared<Buffer>();
      out->device = device;
      const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage};
      check(vkCreateBuffer(device, &info, nullptr, &out->handle));
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements(device, out->handle, &requirements);
      out->memory = allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      check(vkBindBufferMemory(device, out->handle, out->memory, 0));
      void *data = nullptr;
      check(vkMapMemory(device, out->memory, 0, VK_WHOLE_SIZE, 0, &data));
      out->data = static_cast<uint8_t *>(data);
      std::memset(out->data, 0, size_t(bytes));
      return out;
    }
    std::shared_ptr<Pool> pool(const std::vector<VkDescriptorPoolSize> &sizes, uint32_t sets) {
      auto out = std::make_shared<Pool>();
      out->device = device;
      const VkDescriptorPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                            .maxSets = sets,
                                            .poolSizeCount = uint32_t(sizes.size()),
                                            .pPoolSizes = sizes.data()};
      check(vkCreateDescriptorPool(device, &info, nullptr, &out->handle));
      return out;
    }
    VkDescriptorSet descriptorSet(const Pool &from, VkDescriptorSetLayout layout) {
      const VkDescriptorSetAllocateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                             .descriptorPool = from.handle,
                                             .descriptorSetCount = 1,
                                             .pSetLayouts = &layout};
      VkDescriptorSet out{};
      check(vkAllocateDescriptorSets(device, &info, &out));
      return out;
    }
    VkPipelineLayout pipelineLayout(VkDescriptorSetLayout set, uint32_t pushBytes) {
      const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
      const VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                            .setLayoutCount = 1,
                                            .pSetLayouts = &set,
                                            .pushConstantRangeCount = 1,
                                            .pPushConstantRanges = &push};
      VkPipelineLayout out{};
      check(pipeline::createPipelineLayout(device, &info, nullptr, &out));
      return out;
    }
    // Null while it is being compiled in the background.
    VkPipeline pipelineOf(const uint32_t *code, size_t bytes, const char *entry, const std::string &name,
                          VkPipelineLayout layout) {
      pipeline::nameCode(code, name.c_str());
      const VkShaderModuleCreateInfo moduleInfo{
          .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code};
      VkShaderModule module{};
      check(pipeline::createShaderModule(device, &moduleInfo, nullptr, &module));
      const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                             .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                       .module = module,
                                                       .pName = entry},
                                             .layout = layout};
      VkPipeline out{};
      const auto result = pipeline::createComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &out);
      pipeline::destroyShaderModule(device, module, nullptr);
      if (result == VK_SUCCESS)
        return out;
      if (out)
        pipeline::destroyPipeline(device, out, nullptr);
      if (result != VK_NOT_READY)
        throw result;
      return VK_NULL_HANDLE;
    }

    VkSampler sampler(VkFilter filter, VkSamplerAddressMode mode) {
      const VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                     .magFilter = filter,
                                     .minFilter = filter,
                                     .addressModeU = mode,
                                     .addressModeV = mode,
                                     .addressModeW = mode};
      VkSampler out{};
      check(pipeline::createSampler(device, &info, nullptr, &out));
      return out;
    }
    void createShared() {
      if (!linear)
        linear = sampler(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
      if (!nearest)
        nearest = sampler(VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
      if (!repeating)
        repeating = sampler(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
      if (!helperSet) {
        VkDescriptorSetLayoutBinding bindings[3];
        for (uint32_t i = 0; i < 3; ++i)
          bindings[i] = {.binding = i,
                         .descriptorType =
                             i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                         .descriptorCount = 1,
                         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
        const VkDescriptorSetLayoutCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings};
        check(pipeline::createDescriptorSetLayout(device, &info, nullptr, &helperSet));
      }
      if (!helperLayout)
        helperLayout = pipelineLayout(helperSet, 8);
      if (!helperPool) {
        const uint32_t sets = gpuFrameCount * stageCount * 2;
        auto created = pool(
            {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, sets}}, sets);
        for (auto &perSlot : helperSets)
          for (auto &perStage : perSlot)
            for (auto &set : perStage)
              set = descriptorSet(*created, helperSet);
        helperPool = std::move(created);
      }
    }
    bool createHelper(Helper helper) {
      if (helpers[helper])
        return true;
      const struct {
        const uint32_t *code;
        size_t bytes;
        const char *name;
      } sources[HelperCount] = {
          {remixfxOpenShader, sizeof(remixfxOpenShader), "RemixFX picture in"},
          {remixfxStoreShader, sizeof(remixfxStoreShader), "RemixFX picture out"},
          {remixfxStoreWideShader, sizeof(remixfxStoreWideShader), "RemixFX picture out (32-bit float)"},
          {remixfxShowShader, sizeof(remixfxShowShader), "RemixFX display out"},
          {remixfxShowWideShader, sizeof(remixfxShowWideShader), "RemixFX display out (HDR10)"},
      };
      const auto &source = sources[helper];
      helpers[helper] = pipelineOf(source.code, source.bytes, "main", source.name, helperLayout);
      return helpers[helper] != VK_NULL_HANDLE;
    }

    // Layouts and pipelines of an effect that is switched on.
    bool createPipelines(Effect &effect) {
      bool ready = true;
      for (size_t i = 0; i < effect.passes.size(); ++i) {
        auto &pass = effect.passes[i];
        if (pass.pipeline)
          continue;
        effect.device = device;
        if (!pass.setLayout) {
          std::vector<VkDescriptorSetLayoutBinding> bindings;
          for (const auto &used : pass.slots)
            bindings.push_back({.binding = used.binding,
                                .descriptorType = descriptorOf(used.type),
                                .descriptorCount = 1,
                                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT});
          const VkDescriptorSetLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = uint32_t(bindings.size()),
                                                     .pBindings = bindings.data()};
          check(pipeline::createDescriptorSetLayout(device, &info, nullptr, &pass.setLayout));
        }
        if (!pass.layout)
          pass.layout = pipelineLayout(pass.setLayout, remixfx::pushBytes);
        // Every pass is asked for at once: they compile side by side.
        pass.pipeline = pipelineOf(pass.code.data(), pass.code.size() * 4, pass.module.entryPoint.c_str(),
                                   "RemixFX " + effect.manifest.id + "/" + effect.manifest.passes[i].id, pass.layout);
        ready &= pass.pipeline != VK_NULL_HANDLE;
      }
      return ready;
    }
    void createSets(Effect &effect) {
      if (effect.pool)
        return;
      std::unordered_map<uint32_t, uint32_t> counts;
      for (const auto &pass : effect.passes)
        for (const auto &used : pass.slots)
          counts[uint32_t(descriptorOf(used.type))] += gpuFrameCount;
      std::vector<VkDescriptorPoolSize> sizes;
      for (const auto &[type, count] : counts)
        sizes.push_back({VkDescriptorType(type), count});
      auto created = pool(sizes, uint32_t(effect.passes.size()) * gpuFrameCount);
      for (auto &pass : effect.passes)
        for (auto &set : pass.sets)
          set = descriptorSet(*created, pass.setLayout);
      effect.pool = std::move(created);
    }
    void releaseScratch(Effect &effect) {
      for (size_t i = 0; i < effect.textures.size(); ++i) {
        const auto &texture = effect.manifest.textures[i];
        if (texture.file.empty() && !texture.persist)
          retire(effect.textures[i]);
      }
    }
    // The textures of the header, made or made again for this picture size.
    void createTextures(VkCommandBuffer command, Effect &effect, VkExtent2D output) {
      const auto &textures = effect.manifest.textures;
      effect.textures.resize(textures.size());
      const bool resized = !same(effect.output, output);
      for (size_t i = 0; i < textures.size(); ++i) {
        const auto &texture = textures[i];
        auto &target = effect.textures[i];
        if (!texture.file.empty()) {
          if (target)
            continue;
          auto &source = effect.pictures[i];
          const VkExtent2D size{source.width, source.height};
          auto staging = buffer(source.bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
          std::memcpy(staging->data, source.bytes.data(), source.bytes.size());
          auto created = image(source.format, size, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
          transition(command, created->handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
          const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                         .imageExtent = {size.width, size.height, 1}};
          vkCmdCopyBufferToImage(command, staging->handle, created->handle, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
          retire(staging);
          target = std::move(created);
          source.bytes = {};
          continue;
        }
        if (target && !resized)
          continue;
        const auto format = formatOf(texture.format);
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
        constexpr auto needed = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((properties.optimalTilingFeatures & needed) != needed)
          throw std::string("the graphics card cannot write the format of its texture '" + texture.id + "'");
        // Rounded up, so that the last column of an odd width is covered.
        const uint32_t divisor = texture.divisor;
        const VkExtent2D size = divisor ? VkExtent2D{std::max((output.width + divisor - 1) / divisor, 1u),
                                                     std::max((output.height + divisor - 1) / divisor, 1u)}
                                        : VkExtent2D{texture.width, texture.height};
        if (std::max(size.width, size.height) > support.maxImage)
          throw std::string("its texture '" + texture.id + "' is too large for the graphics card");
        retire(target);
        target = clearedImage(command, format, size);
        effect.historyInvalid = true;
      }
      effect.output = output;
    }

    void applyGameValues(Effect &effect, float *values) {
      const auto &parameters = effect.manifest.parameters;
      effect.followed.resize(parameters.size());
      std::lock_guard lock(*gameMutex);
      for (size_t i = 0; i < parameters.size(); ++i) {
        const auto &parameter = parameters[i];
        if (parameter.gameValue.empty())
          continue;
        const auto found = gameValues->find(parameter.gameValue);
        const bool follows = found != gameValues->end() &&
                             parseRtxExternalEffectGameValue(found->second, parameter, values + parameter.valueOffset);
        if (follows && !effect.followed[i])
          log("RemixFX effect '" + effect.manifest.id + "': setting '" + parameter.id + "' follows the game value " +
              parameter.gameValue + " = '" + found->second + "'");
        effect.followed[i] = follows;
      }
    }

    // Whether the effect hands its input on unchanged this frame (effect.skipAtZero).
    bool skipped(Effect &effect) {
      if (effect.manifest.skipAtZero < 0)
        return false;
      std::vector<float> values(effect.manifest.parameterValueCount);
      std::copy_n(effect.values.begin(), std::min(values.size(), effect.values.size()), values.begin());
      applyGameValues(effect, values.data());
      const auto &parameter = effect.manifest.parameters[size_t(effect.manifest.skipAtZero)];
      const auto first = values.begin() + parameter.valueOffset;
      return std::none_of(first, first + parameter.valueCount, [](float value) { return value > 0; });
    }

    // One effect from `input` into `output`. False when no pass writes it.
    bool run(VkCommandBuffer command, Effect &effect, const Image &input, const Image &output,
             remixfx::FrameData frameData, const RemixFxScene &scene) {
      const auto &manifest = effect.manifest;
      createSets(effect);
      if (!effect.uniforms)
        effect.uniforms =
            buffer(slotStride * gpuFrameCount, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      createTextures(command, effect, input.size);
      barrier(command);

      frameData.historyInvalid = effect.historyInvalid;
      auto parameters = std::make_unique<remixfx::ParameterData>();
      parameters->valueCount = manifest.parameterValueCount;
      std::copy(effect.values.begin(), effect.values.end(), parameters->values);
      applyGameValues(effect, parameters->values);
      const VkDeviceSize base = slotStride * slot;
      std::memcpy(effect.uniforms->data + base, &frameData, sizeof(frameData));
      std::memcpy(effect.uniforms->data + base + parameterOffset, parameters.get(), sizeof(*parameters));

      remixfx::Push push{.imageSize = {input.size.width, input.size.height},
                         .invImageSize = {1.f / float(input.size.width), 1.f / float(input.size.height)},
                         .timeSeconds = std::chrono::duration<float>(last - start).count(),
                         .frameIndex = frame};
      bool wrote = false;
      for (size_t index = 0; index < effect.passes.size(); ++index) {
        const auto &declared = manifest.passes[index];
        const auto &pass = effect.passes[index];
        const auto set = pass.sets[slot];
        const bool readsOutput = listed(declared.reads, kRtxExternalEffectOutputTexture);
        wrote |= listed(declared.writes, kRtxExternalEffectOutputTexture);

        std::vector<VkDescriptorImageInfo> images(pass.slots.size());
        std::vector<VkDescriptorBufferInfo> buffers(pass.slots.size());
        std::vector<VkWriteDescriptorSet> writes(pass.slots.size());
        for (size_t i = 0; i < pass.slots.size(); ++i) {
          const uint32_t binding = pass.slots[i].binding;
          auto &info = images[i];
          auto &range = buffers[i];
          info = {VK_NULL_HANDLE, noColor->view, VK_IMAGE_LAYOUT_GENERAL};
          range = {effect.uniforms->handle, base, sizeof(remixfx::FrameData)};
          switch (binding) {
          case remixfx::InputColor:
            info.sampler = linear;
            info.imageView = readsOutput ? output.view : input.view;
            break;
          case remixfx::OutputColor:
            info.imageView = output.view;
            break;
          case remixfx::LinearDepth:
            if (frameData.availableInputs & remixfx::InputLinearDepth)
              info.imageView = scene.depth;
            break;
          case remixfx::Motion:
            if (frameData.availableInputs & remixfx::InputMotion)
              info.imageView = scene.motion;
            break;
          case remixfx::WorldNormal:
          case remixfx::SurfaceFlags:
          case remixfx::ObjectPicking:
            info.imageView = noInteger->view;
            break;
          case remixfx::BlueNoise:
            info.imageView = noColor->arrayView;
            break;
          case remixfx::Exposure:
            info.imageView = exposure->view;
            break;
          case remixfx::FocusState:
            info.imageView = noFocus->view;
            break;
          case remixfx::SceneSampler:
            info.sampler = nearest;
            break;
          case remixfx::SceneLinearSampler:
            info.sampler = linear;
            break;
          case remixfx::DistortionVolumes:
            range = {effect.uniforms->handle, base + volumeOffset, volumeBytes};
            break;
          case remixfx::ParameterValues:
            range = {effect.uniforms->handle, base + parameterOffset, sizeof(remixfx::ParameterData)};
            break;
          default:
            if (binding >= remixfx::UserWrite) {
              info.imageView = effect.textures[binding - remixfx::UserWrite]->view;
            } else if (binding >= remixfx::UserRead) {
              const uint32_t texture = binding - remixfx::UserRead;
              info.imageView = effect.textures[texture]->view;
              // Its address mode belongs to the file (texture.<name>.repeat).
              if (!manifest.textures[texture].file.empty())
                info.sampler = manifest.textures[texture].repeat ? repeating : linear;
            }
          }
          writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                       .dstSet = set,
                       .dstBinding = binding,
                       .descriptorCount = 1,
                       .descriptorType = descriptorOf(pass.slots[i].type),
                       .pImageInfo = &info,
                       .pBufferInfo = &range};
        }
        vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);

        const auto &local = pass.module.localSize;
        const VkExtent2D covered = declared.once ? VkExtent2D{local[0], local[1]}
                                   : declared.over == kRtxExternalEffectOutputTexture
                                       ? output.size
                                       : effect.textures[declared.over]->size;
        push.dispatchSize[0] = covered.width;
        push.dispatchSize[1] = covered.height;
        push.passIndex = uint32_t(index);
        gpu::GpuScope scope(command, ("RemixFX " + manifest.id + "/" + declared.id).c_str(), covered);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(command, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(command, (covered.width + local[0] - 1) / local[0], (covered.height + local[1] - 1) / local[1],
                      1);
        scope.close();
        barrier(command);
      }
      effect.historyInvalid = false;
      return wrote;
    }

    void helper(VkCommandBuffer command, Helper which, VkDescriptorSet set, VkImageView picture, VkImageView original,
                VkImageView result, VkExtent2D size, bool encodedTarget, bool swapRedBlue) {
      const VkDescriptorImageInfo images[3] = {{nearest, picture, VK_IMAGE_LAYOUT_GENERAL},
                                               {nearest, original, VK_IMAGE_LAYOUT_GENERAL},
                                               {VK_NULL_HANDLE, result, VK_IMAGE_LAYOUT_GENERAL}};
      VkWriteDescriptorSet writes[3];
      for (uint32_t i = 0; i < 3; ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstSet = set,
                     .dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType =
                         i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     .pImageInfo = &images[i]};
      vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
      const uint32_t push[2] = {encodedTarget, swapRedBlue};
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, helpers[which]);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, helperLayout, 0, 1, &set, 0, nullptr);
      vkCmdPushConstants(command, helperLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
      vkCmdDispatch(command, (size.width + 7) / 8, (size.height + 7) / 8, 1);
    }

    void createEmptyInputs(VkCommandBuffer command) {
      if (!noColor)
        noColor = clearedImage(command, VK_FORMAT_R8G8B8A8_UNORM, {1, 1}, false, true);
      if (!noInteger)
        noInteger = clearedImage(command, VK_FORMAT_R32_UINT, {1, 1});
      if (!noFocus)
        noFocus = clearedImage(command, VK_FORMAT_R32_SFLOAT, {1, 1}, true);
      if (!exposure)
        exposure = clearedImage(command, VK_FORMAT_R32_SFLOAT, {1, 1}, true);
    }
    Chain &chain(VkCommandBuffer command, uint32_t stage, VkExtent2D size) {
      auto &own = chains[stage];
      if (own.images[0] && same(own.size, size))
        return own;
      const auto &other = chains[1 - stage];
      Chain next;
      next.size = size;
      if (other.images[0] && same(other.size, size))
        next = other;
      else
        for (auto &made : next.images)
          made = clearedImage(command, VK_FORMAT_R16G16B16A16_SFLOAT, size);
      for (auto &old : own.images)
        retire(old);
      return own = next;
    }

    void pump() {
      if (loading && loading->done) {
        if (loading->thread.joinable())
          loading->thread.join();
        if (loading->folder == settings.folder) {
          for (auto &effect : effects)
            retire(effect);
          effects = std::move(loading->effects);
          folderFound = loading->found;
          loadedFolder = loading->folder;
          settingsChanged = true;
          const auto usable = std::count_if(effects.begin(), effects.end(), [](const auto &e) { return !e->failed; });
          if (!folderFound)
            log("RemixFX: no effects folder at " + shown(loading->folder));
          else
            log("RemixFX: " + std::to_string(usable) + " of " + std::to_string(effects.size()) +
                " effects loaded from " + shown(loading->folder));
        }
        loading.reset();
      }
      if (!loading && settings.enabled && !settings.folder.empty() && loadedFolder != settings.folder) {
        loading = std::make_unique<Loading>();
        loading->folder = settings.folder;
        loading->support = support;
        loading->log = log;
        auto work = [job = loading.get()] {
          try {
            job->run();
          } catch (...) {
            job->log("RemixFX: the effects folder could not be read");
          }
          job->done = true;
        };
        try {
          loading->thread = std::thread(work);
        } catch (const std::system_error &) {
          work(); // no thread to be had: here and now
        }
      }
    }
    void applySettings() {
      const auto states = parseRemixFxAssignments(settings.states), values = parseRemixFxAssignments(settings.values);
      for (auto &effect : effects) {
        if (effect->failed && effect->passes.empty())
          continue; // it never loaded; its header may be empty
        const bool enabled = remixFxEnabled(effect->manifest, states);
        if (enabled != effect->enabled) {
          effect->enabled = enabled;
          effect->historyInvalid = true;
          if (effect->settled)
            log("RemixFX effect '" + effect->manifest.id + "' switched " + (enabled ? "on" : "off"));
        }
        effect->settled = true;
        effect->values = remixFxParameterValues(effect->manifest, values);
      }
    }
    void readTimes() {
      auto &list = timed[slot];
      for (uint32_t i = 0; i < list.size(); ++i) {
        uint64_t stamps[2]{};
        if (vkGetQueryPoolResults(device, queries[slot], i * 2, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
          continue;
        const float now = float(double((stamps[1] - stamps[0]) & timestampMask) * period);
        auto &shownTime = list[i]->milliseconds;
        shownTime = shownTime > 0 ? shownTime + (now - shownTime) * .1f : now;
      }
      list.clear();
    }
  };

  RemixFx::RemixFx() = default;
  RemixFx::~RemixFx() { destroy(); }

  void RemixFx::initialize(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily, uint32_t apiVersion,
                           Log log) {
    destroy();
    auto gpu = std::make_unique<Gpu>();
    auto &g = *gpu;
    g.physical = physical;
    g.device = device;
    g.log = std::move(log);
    g.gameMutex = &m_gameMutex;
    g.gameValues = &m_gameValues;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(physical, &features);
    auto &s = g.support;
    apiVersion = std::min(apiVersion, properties.apiVersion);
    s.spirv = apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)   ? 0x10600
              : apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0) ? 0x10500
              : apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0) ? 0x10300
                                                              : 0x10000;
    s.formatless = features.shaderStorageImageReadWithoutFormat && features.shaderStorageImageWriteWithoutFormat;
    s.extendedFormats = features.shaderStorageImageExtendedFormats;
    s.maxImage = properties.limits.maxImageDimension2D;
    std::copy_n(properties.limits.maxComputeWorkGroupSize, 3, s.maxGroupSize);
    s.maxInvocations = properties.limits.maxComputeWorkGroupInvocations;
    if (apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
      VkPhysicalDeviceSubgroupProperties groups{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
      VkPhysicalDeviceProperties2 all{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &groups};
      vkGetPhysicalDeviceProperties2(physical, &all);
      if (groups.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT)
        s.groups = groups.supportedOperations;
    }
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    const uint32_t bits = queueFamily < count ? families[queueFamily].timestampValidBits : 0;
    g.timestampMask = bits >= 64 ? UINT64_MAX : (uint64_t(1) << bits) - 1;
    const VkQueryPoolCreateInfo queryInfo{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                          .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                          .queryCount = Gpu::timedEffects * 2};
    bool timing = bits != 0;
    for (auto &pool : g.queries)
      timing = timing && vkCreateQueryPool(device, &queryInfo, nullptr, &pool) == VK_SUCCESS;
    g.period = timing ? double(properties.limits.timestampPeriod) / 1e6 : 0;
    m_gpu = std::move(gpu);
  }
  void RemixFx::destroy() { m_gpu.reset(); }

  void RemixFx::configure(const RemixFxSettings &settings) {
    if (!m_gpu)
      return;
    auto &g = *m_gpu;
    std::lock_guard lock(g.mutex);
    if (g.settings.enabled == settings.enabled && g.settings.folder == settings.folder &&
        g.settings.states == settings.states && g.settings.values == settings.values)
      return;
    g.settings = settings;
    g.settingsChanged = true;
  }
  void RemixFx::setGameValue(const std::string &key, const std::string &value) {
    std::lock_guard lock(m_gameMutex);
    if (m_gameValues.insert_or_assign(key, value).second)
      m_newGameValues.push_back(key);
  }
  std::vector<RemixFxStatus> RemixFx::status() const {
    std::vector<RemixFxStatus> out;
    if (!m_gpu)
      return out;
    std::lock_guard lock(m_gpu->mutex);
    for (const auto &effect : m_gpu->effects) {
      RemixFxStatus status{.id = effect->manifest.id,
                           .name = effect->manifest.name,
                           .display = effect->stage() == Stage::Display,
                           .enabled = effect->enabled,
                           .failed = effect->failed,
                           .message = effect->message};
      const bool runs = effect->enabled && m_gpu->settings.enabled;
      if (runs && !effect->failed)
        status.message =
            effect->ready() ? m_gpu->stageFailure[uint32_t(effect->stage())] : "Getting its shaders ready.";
      if (runs && effect->ready())
        status.milliseconds = effect->milliseconds;
      out.push_back(std::move(status));
    }
    return out;
  }
  std::string RemixFx::folderStatus() const {
    if (!m_gpu)
      return "Not available yet.";
    std::lock_guard lock(m_gpu->mutex);
    const auto &g = *m_gpu;
    if (g.settings.folder.empty())
      return "No effects folder is set.";
    if (g.loadedFolder != g.settings.folder)
      return g.settings.enabled ? "Looking for effects in " + shown(g.settings.folder) : "";
    if (!g.folderFound)
      return "There is no folder " + shown(g.settings.folder);
    return g.effects.empty() ? "There are no effects in " + shown(g.settings.folder) : "";
  }

  void RemixFx::beginFrame(VkCommandBuffer command, uint32_t slot) {
    if (!m_gpu || slot >= gpuFrameCount)
      return;
    auto &g = *m_gpu;
    std::lock_guard lock(g.mutex);
    g.slot = slot;
    ++g.frame;
    const auto now = Clock::now();
    g.delta = g.frame > 1 ? std::chrono::duration<float>(now - g.last).count() : 0;
    g.last = now;
    // The frames that used a replaced object are done once every slot has
    // been recorded again.
    for (auto &old : g.retired)
      ++old.frames;
    std::erase_if(g.retired, [](const auto &old) { return old.frames > gpuFrameCount + 1; });
    g.readTimes();
    g.pump();
    if (std::exchange(g.settingsChanged, false))
      g.applySettings();
    // Game values that nothing follows, once the effects are known.
    if (g.settings.enabled && !g.loading && g.loadedFolder == g.settings.folder) {
      std::vector<std::string> fresh;
      {
        std::lock_guard values(m_gameMutex);
        fresh.swap(m_newGameValues);
      }
      for (const auto &key : fresh)
        if (std::none_of(g.effects.begin(), g.effects.end(), [&](const auto &effect) {
              const auto &parameters = effect->manifest.parameters;
              return std::any_of(parameters.begin(), parameters.end(),
                                 [&](const auto &parameter) { return parameter.gameValue == key; });
            }))
          g.log("RemixFX: no effect follows the game value " + key);
    }

    bool wanted[stageCount]{};
    std::fill_n(g.work, stageCount, false);
    for (auto &pointer : g.effects) {
      auto &effect = *pointer;
      if (!g.settings.enabled || !effect.enabled || effect.failed) {
        g.releaseScratch(effect);
        effect.milliseconds = 0;
        // Its kept history is older than one frame when it runs again.
        effect.historyInvalid = true;
        continue;
      }
      const auto stage = uint32_t(effect.stage());
      wanted[stage] = true;
      try {
        g.work[stage] |= g.createPipelines(effect);
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        g.fail(effect, "the graphics driver refused its shaders (Vulkan error " + std::to_string(error) + ")");
      }
    }
    for (uint32_t stage = 0; stage < stageCount; ++stage) {
      if (!g.stageFailure[stage].empty())
        g.work[stage] = false;
      if (!wanted[stage]) {
        for (auto &image : g.chains[stage].images)
          g.retire(image);
        if (Stage(stage) == Stage::Display) {
          g.retire(g.raw);
          g.retire(g.encoded);
        }
      }
    }
    if ((g.work[0] || g.work[1]) && g.period > 0)
      vkCmdResetQueryPool(command, g.queries[slot], 0, Gpu::timedEffects * 2);
  }
  bool RemixFx::pending(Stage stage) const {
    if (!m_gpu)
      return false;
    std::lock_guard lock(m_gpu->mutex);
    return m_gpu->work[uint32_t(stage)];
  }

  void RemixFx::record(VkCommandBuffer command, Stage where, const RemixFxTarget &target, const RemixFxScene &scene) {
    if (!m_gpu)
      return;
    auto &g = *m_gpu;
    std::lock_guard lock(g.mutex);
    const auto stage = uint32_t(where);
    if (!g.work[stage] || !target.image || !target.extent.width || !target.extent.height)
      return;
    const bool display = where == Stage::Display;
    const bool wide = target.format == (display ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT);
    const bool swapRedBlue = target.format == VK_FORMAT_B8G8R8A8_UNORM || target.format == VK_FORMAT_B8G8R8A8_SRGB;
    const auto store = display ? (wide ? ShowWide : Show) : (wide ? StoreWide : Store);
    // The target's own layout serves its copies where it is GENERAL.
    const bool general = target.layout == VK_IMAGE_LAYOUT_GENERAL;
    const auto source = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               destination = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    Chain chain;
    try {
      g.createShared();
      if (const bool open = g.createHelper(Open), stored = g.createHelper(store); !open || !stored)
        return;
      g.createEmptyInputs(command);
      chain = g.chain(command, stage, target.extent);
      if (display && (!g.raw || !same(g.raw->size, target.extent) || g.rawFormat != target.format)) {
        // The frame's values as they are stored, without an sRGB conversion.
        const auto plain = wide          ? VK_FORMAT_R16G16B16A16_SFLOAT
                           : swapRedBlue ? VK_FORMAT_B8G8R8A8_UNORM
                                         : VK_FORMAT_R8G8B8A8_UNORM;
        auto raw = g.image(plain, target.extent, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        auto encoded = g.image(wide ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM, target.extent,
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        for (const auto &made : {raw, encoded})
          transition(command, made->handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        g.retire(g.raw);
        g.retire(g.encoded);
        g.raw = std::move(raw);
        g.encoded = std::move(encoded);
        g.rawFormat = target.format;
      }
    } catch (VkResult error) {
      if (error == VK_ERROR_DEVICE_LOST)
        throw;
      g.stageFailure[stage] =
          "The graphics card had no room for the effects (Vulkan error " + std::to_string(error) + ").";
      g.log("RemixFX: " + g.stageFailure[stage]);
      g.work[stage] = false;
      return;
    }

    remixfx::FrameData frameData{};
    remixfx::Camera none;
    none.renderSize[0] = target.extent.width;
    none.renderSize[1] = target.extent.height;
    const bool camera = remixfx::fillCamera(frameData, scene.valid ? scene.camera : none);
    frameData.outputSize[0] = target.extent.width;
    frameData.outputSize[1] = target.extent.height;
    frameData.meterToWorldScale = scene.metersToWorld;
    frameData.linearDepthMissValue = scene.depthMiss;
    frameData.deltaTimeSeconds = g.delta;
    frameData.cameraCut = scene.cameraCut;
    // The frame holds plain radiance: no pre-exposure in this renderer.
    frameData.preExposure = frameData.preExposureHistoryRatio = 1;
    if (scene.valid && camera) {
      frameData.availableInputs |= scene.depth ? uint32_t(remixfx::InputLinearDepth) : 0;
      frameData.availableInputs |= scene.motion ? uint32_t(remixfx::InputMotion) : 0;
      frameData.availableInputs |= remixfx::InputExposure;
    }

    // With every effect of the stage skipped the picture stays as it is: no
    // copies either.
    bool idle = true;
    for (const auto &pointer : g.effects) {
      auto &effect = *pointer;
      effect.skipped = effect.enabled && effect.ready() && effect.stage() == where && g.skipped(effect);
      idle = idle && (effect.skipped || !effect.enabled || !effect.ready() || effect.stage() != where);
    }
    if (idle)
      return;

    gpu::GpuScope copies(command, display ? "RemixFX display picture in" : "RemixFX picture in", target.extent);
    barrier(command);
    Gpu::clear(command, *g.exposure, scene.valid ? scene.exposure : 1.f);
    if (display) {
      if (!general)
        transition(command, target.image, target.layout, source);
      copyImage(command, target.image, source, g.raw->handle, VK_IMAGE_LAYOUT_GENERAL, target.extent);
    }
    barrier(command);
    auto &sets = g.helperSets[g.slot][stage];
    const auto original = display ? g.raw->view : target.view;
    g.helper(command, Open, sets[0], original, original, chain.images[0]->view, target.extent, display, false);
    barrier(command);
    copies.close();

    uint32_t current = 0;
    bool changed = false;
    for (auto &pointer : g.effects) {
      auto &effect = *pointer;
      if (!effect.enabled || !effect.ready() || effect.stage() != where || effect.skipped)
        continue;
      auto &timed = g.timed[g.slot];
      const uint32_t query = uint32_t(timed.size());
      const bool timing = g.period > 0 && query < Gpu::timedEffects;
      try {
        if (timing) {
          vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.queries[g.slot], query * 2);
          timed.push_back(pointer);
        }
        const bool wrote = g.run(command, effect, *chain.images[current], *chain.images[1 - current], frameData, scene);
        if (timing)
          vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.queries[g.slot], query * 2 + 1);
        if (wrote) {
          current = 1 - current;
          changed = true;
        }
      } catch (VkResult error) {
        if (error == VK_ERROR_DEVICE_LOST)
          throw;
        g.fail(effect, "the graphics card had no room for it (Vulkan error " + std::to_string(error) + ")");
      } catch (const std::string &reason) {
        g.fail(effect, reason);
      }
    }

    gpu::GpuScope back(command, display ? "RemixFX display picture out" : "RemixFX picture out", target.extent);
    barrier(command);
    if (changed) {
      g.helper(command, store, sets[1], chain.images[current]->view, original, display ? g.encoded->view : target.view,
               target.extent, display, swapRedBlue);
      barrier(command);
    }
    if (display) {
      if (changed) {
        if (!general)
          transition(command, target.image, source, destination);
        copyImage(command, g.encoded->handle, VK_IMAGE_LAYOUT_GENERAL, target.image, destination, target.extent);
      }
      if (!general)
        transition(command, target.image, changed ? destination : source, target.layout);
      barrier(command);
    }
  }
} // namespace remix::postfx
