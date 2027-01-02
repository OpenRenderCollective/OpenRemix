#include "runtime/host_passes.h"
#include "runtime/host_pass_order.h"
#if !defined(REMIX_METAL)
#include "runtime/pipelines.h"
#include "upscale/shaders/embedded.h"
#endif
#include <algorithm>
#include <iterator>
#include <cstring>
#include <stdexcept>
#include <tuple>

namespace remix {
  namespace {
    // REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT: the Vulkan tracer alone composes it.
#if defined(REMIX_METAL)
    constexpr bool kSurfacePaint = false;
#else
    constexpr bool kSurfacePaint = true;
#endif
    constexpr uint32_t kMaxBindings = 4, kMaxAttributes = 16, kMaxBuffers = 8, kMaxSamplers = 21;
#if !defined(REMIX_METAL)
    // A host shader binding's descriptor type (REMIXAPI_HOST_BINDING_*).
    VkDescriptorType descriptorType(uint32_t type) {
      switch (type) {
      case REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT:
        return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      case REMIXAPI_HOST_BINDING_SAMPLED_IMAGE_EXT:
        return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      case REMIXAPI_HOST_BINDING_SAMPLER_STATE_EXT:
        return VK_DESCRIPTOR_TYPE_SAMPLER;
      default:
        return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      }
    }
    void check(VkResult result) {
      if (result != VK_SUCCESS)
        throw result;
    }
    constexpr VkDeviceSize kSlotMinimum = 256 * 1024;
    constexpr VkFormat kFrameDepth = VK_FORMAT_D32_SFLOAT; // REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT's
    constexpr VkAccessFlags all = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    constexpr VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    // The module's own targets, past the handles the API reserves: the copy a
    // pass samples the frame through while drawing it, and edge smoothing's
    // (the frame before a run of draws, the mask of what the run changed, the
    // smoothed frame).
    constexpr remixapi_HostTargetHandleEXT kScratch = ~0ull, kEdgeBefore = ~1ull, kEdgeMask = ~2ull,
                                           kEdgeSmoothed = ~3ull, kOwnTargets = ~15ull;
    // Pass::edge: edge smoothing's passes, in the order they run. Each needs
    // the one before it to have run (a pipeline still compiling skips its
    // pass: the frame is then left as the host's draws made it).
    enum : uint8_t { kEdgeCopy = 1, kEdgeMaskDraw, kEdgeResolve, kEdgeCopyBack };
    // Runs smoothed in a frame: each costs two copies and two fullscreen passes.
    constexpr uint32_t kMaxEdgeRuns = 4;
    // The frame's copy keeps the swapchain's channel order, raw (UNORM): the
    // host's shaders read and write its bytes as D3D9 does without sRGB states.
    VkFormat unorm(VkFormat format) {
      switch (format) {
      case VK_FORMAT_B8G8R8A8_SRGB:
        return VK_FORMAT_B8G8R8A8_UNORM;
      case VK_FORMAT_R8G8B8A8_SRGB:
        return VK_FORMAT_R8G8B8A8_UNORM;
      default:
        return format;
      }
    }
    // An 8-bit format's sRGB sibling (UNDEFINED: none).
    VkFormat srgbSibling(VkFormat format) {
      switch (format) {
      case VK_FORMAT_B8G8R8A8_UNORM:
        return VK_FORMAT_B8G8R8A8_SRGB;
      case VK_FORMAT_R8G8B8A8_UNORM:
        return VK_FORMAT_R8G8B8A8_SRGB;
      default:
        return VK_FORMAT_UNDEFINED;
      }
    }
    bool fits(const int32_t rect[4], VkExtent2D extent) {
      return rect[2] == 0 ||
             (rect[0] >= 0 && rect[1] >= 0 && rect[2] > 0 && rect[3] > 0 &&
              uint32_t(rect[0] + rect[2]) <= extent.width && uint32_t(rect[1] + rect[3]) <= extent.height);
    }
#endif
    // A list's flags (remixapi_HostPassListFlagsEXT), when it has them; false: they are invalid.
    bool listFlags(const remixapi_HostPassListEXT &list, const uint32_t *&flags, uint32_t &count) {
      for (auto *next = static_cast<const remixapi_HostPassListFlagsEXT *>(list.pNext); next;
           next = static_cast<const remixapi_HostPassListFlagsEXT *>(next->pNext))
        if (next->sType == REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_FLAGS_EXT) {
          if (next->flagCount && !next->flags)
            return false;
          flags = next->flags;
          count = std::min(next->flagCount, list.passCount);
        }
      return true;
    }
  } // namespace

#if !defined(REMIX_METAL)

  void HostPasses::initialize(VkPhysicalDevice physical, VkDevice device) {
    m_physical = physical;
    m_device = device;
    vkGetPhysicalDeviceMemoryProperties(physical, &m_memory);
  }

  void HostPasses::destroy() {
    for (auto &[handle, target] : m_targets)
      destroyTarget(target);
    m_targets.clear();
    for (auto &[frame, target] : m_retired)
      destroyTarget(target);
    m_retired.clear();
    for (auto &slot : m_slots) {
      if (slot.pool)
        vkDestroyDescriptorPool(m_device, slot.pool, nullptr);
      if (slot.mapped)
        vkUnmapMemory(m_device, slot.memory);
      if (slot.buffer)
        vkDestroyBuffer(m_device, slot.buffer, nullptr);
      if (slot.memory)
        vkFreeMemory(m_device, slot.memory, nullptr);
      slot = {};
    }
    // Pipelines, layouts, samplers and modules belong to the pipeline service.
    m_pipelines.clear();
    m_layouts.clear();
    m_edgeVertex.reset();
    m_edgeMask.reset();
    m_edgeResolve.reset();
    m_edgeFailed = false;
    m_begun.reset();
    std::lock_guard lock(m_mutex);
    m_shaders.clear();
    m_pending.clear();
    m_prepared.clear();
    m_device = VK_NULL_HANDLE;
  }

  uint32_t HostPasses::memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const {
    for (uint32_t type = 0; type < m_memory.memoryTypeCount; ++type)
      if ((bits & (1u << type)) && (m_memory.memoryTypes[type].propertyFlags & flags) == flags)
        return type;
    throw VK_ERROR_FEATURE_NOT_PRESENT;
  }

  bool HostPasses::ready() const { return m_device != VK_NULL_HANDLE; }

  bool HostPasses::createModule(Shader &shader) {
    static_assert(formatRgba8 == VK_FORMAT_R8G8B8A8_UNORM && formatBgra8 == VK_FORMAT_B8G8R8A8_UNORM);
    shader.stage = shader.vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkShaderModuleCreateInfo ci{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                      .codeSize = shader.code.size() * 4,
                                      .pCode = shader.code.data()};
    return pipeline::createShaderModule(m_device, &ci, nullptr, &shader.module) == VK_SUCCESS;
  }
#endif

  remixapi_ErrorCode HostPasses::registerShader(const remixapi_HostShaderInfoEXT &info,
                                                remixapi_HostShaderHandleEXT &out) {
    out = 0;
    if (!ready() || !info.code || info.codeBytes < 20 || info.codeBytes % 4 || info.codeBytes > (64u << 20) ||
        (info.stage != REMIXAPI_HOST_SHADER_VERTEX_EXT && info.stage != REMIXAPI_HOST_SHADER_FRAGMENT_EXT) ||
        (info.bindingCount && !info.bindings) || info.bindingCount > 128 || info.pushConstantBytes > 128)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    // Binding numbers as the host's compiler gives them: DXVK's D3D11 layout
    // numbers a stage's slots past the others' (a vertex shader's constant
    // buffers from 160).
    for (uint32_t i = 0; i < info.bindingCount; ++i)
      if (info.bindings[i].type > REMIXAPI_HOST_BINDING_SAMPLER_STATE_EXT || info.bindings[i].binding > 4095)
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    Shader shader;
    shader.vertex = info.stage == REMIXAPI_HOST_SHADER_VERTEX_EXT;
    shader.code.assign(info.code, info.code + info.codeBytes / 4);
    shader.bindings.assign(info.bindings, info.bindings + info.bindingCount);
    shader.pushBytes = info.pushConstantBytes;
    if (!createModule(shader))
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    std::lock_guard lock(m_mutex);
    out = m_nextShader++;
    m_shaders.emplace(out, std::make_shared<Shader>(std::move(shader)));
    m_stats.shaders = uint32_t(m_shaders.size());
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode HostPasses::destroyShader(remixapi_HostShaderHandleEXT shader) {
    std::lock_guard lock(m_mutex);
    if (!m_shaders.erase(shader))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    m_stats.shaders = uint32_t(m_shaders.size());
    return REMIXAPI_ERROR_CODE_SUCCESS; // its modules and pipelines stay interned
  }

  void HostPasses::setEnabled(bool enabled) {
    if (m_enabled.exchange(enabled) == enabled || enabled)
      return;
    // Off: only the passes replayed regardless stay (with the uploads, which
    // they may sample).
    std::lock_guard lock(m_mutex);
    std::erase_if(m_pending, [](const Pass &pass) { return !pass.always; });
  }

  remixapi_ErrorCode HostPasses::copyPass(const remixapi_HostPassEXT &info, uint32_t flags, Pass &pass) const {
    pass.info = info;
    pass.always = flags & REMIXAPI_HOST_PASS_ALWAYS_EXT;
    pass.sceneDepthTerms = flags & REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT;
    pass.srgbWrite = flags & REMIXAPI_HOST_PASS_SRGB_WRITE_EXT;
    pass.hud = flags & REMIXAPI_HOST_PASS_HUD_EXT;
    const bool frameDepthTarget = info.target == REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT;
    const bool paintTarget = kSurfacePaint && info.target == REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT;
    if (info.kind > REMIXAPI_HOST_PASS_CLEAR_EXT || (paintTarget && info.kind != REMIXAPI_HOST_PASS_DRAW_EXT) ||
        (info.target >= REMIXAPI_HOST_TARGET_RESERVED_EXT && !frameDepthTarget && !paintTarget) ||
        (info.kind == REMIXAPI_HOST_PASS_COPY_EXT &&
         (info.source >= REMIXAPI_HOST_TARGET_RESERVED_EXT || frameDepthTarget)) ||
        (info.depth && ((info.depth & 0xff) > 8 || (info.target && !frameDepthTarget))))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    if (info.target && !frameDepthTarget && !paintTarget &&
        (!info.targetWidth || !info.targetHeight || info.targetWidth > 16384 || info.targetHeight > 16384 ||
         info.targetChannels > REMIXAPI_HOST_CHANNELS_NO_ALPHA_EXT))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    if (info.kind == REMIXAPI_HOST_PASS_DRAW_EXT) {
      if (!m_shaders.count(info.vertexShader) || !m_shaders.count(info.fragmentShader) ||
          info.bufferCount > kMaxBuffers || info.samplerCount > kMaxSamplers ||
          info.vertexBindingCount > kMaxBindings || info.attributeCount > kMaxAttributes ||
          (info.bufferCount && !info.buffers) || (info.samplerCount && !info.samplers) ||
          (info.vertexBindingCount && !info.vertexBindings) || (info.attributeCount && !info.attributes) ||
          !info.indices || !info.indexCount || info.indexCount > (1u << 20) || info.topology > 2 ||
          info.pushConstantBytes > 128 || (info.pushConstantBytes && !info.pushConstants) || info.srcColorBlend > 18 ||
          info.dstColorBlend > 18 || info.srcAlphaBlend > 18 || info.dstAlphaBlend > 18 || info.colorBlendOp > 4 ||
          info.alphaBlendOp > 4)
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      pass.buffers.assign(info.buffers, info.buffers + info.bufferCount);
      pass.samplers.assign(info.samplers, info.samplers + info.samplerCount);
      pass.vertexBindings.assign(info.vertexBindings, info.vertexBindings + info.vertexBindingCount);
      pass.attributes.assign(info.attributes, info.attributes + info.attributeCount);
      size_t bytes = info.pushConstantBytes;
      for (const auto &b : pass.buffers) {
        if (!b.data || !b.bytes || b.bytes > (1u << 20))
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
        bytes += b.bytes;
      }
      for (const auto &v : pass.vertexBindings) {
        if (!v.data || !v.bytes || !v.stride || v.bytes > (16u << 20))
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
        bytes += v.bytes;
      }
      for (const auto &a : pass.attributes)
        if (a.binding >= info.vertexBindingCount || a.location > 31)
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      for (const auto &s : pass.samplers)
        if (s.addressU > 3 || s.addressV > 3 ||
            (s.target >= REMIXAPI_HOST_TARGET_RESERVED_EXT && s.target != REMIXAPI_HOST_TARGET_VIEW_DEPTH_EXT &&
             s.target != REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT &&
             s.target != REMIXAPI_HOST_TARGET_VIEW_TRANSMITTANCE_EXT &&
             s.target != REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT))
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      // One copy of every byte, in a known order (see record).
      pass.data.reserve(bytes);
      auto append = [&](const void *data, size_t size) {
        const auto *p = static_cast<const uint8_t *>(data);
        pass.data.insert(pass.data.end(), p, p + size);
      };
      for (const auto &b : pass.buffers)
        append(b.data, b.bytes);
      if (info.pushConstantBytes)
        append(info.pushConstants, info.pushConstantBytes);
      for (const auto &v : pass.vertexBindings)
        append(v.data, v.bytes);
      pass.indices.assign(info.indices, info.indices + info.indexCount);
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode HostPasses::submit(const remixapi_HostPassListEXT &list) {
    if ((list.passCount && !list.passes) || list.passCount > 1024)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    const uint32_t *flags = nullptr;
    uint32_t flagCount = 0;
    if (!listFlags(list, flags, flagCount))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    // The setting off: only the passes flagged to run regardless; the rest are
    // dropped unchecked, as before the flag.
    const bool enabled = m_enabled;
    uint32_t always = 0, dropped = 0;
    for (uint32_t i = 0; i < flagCount; ++i)
      always += (flags[i] & REMIXAPI_HOST_PASS_ALWAYS_EXT) != 0;
    if (!enabled && !always) {
      std::lock_guard lock(m_mutex);
      m_pending.clear();
      m_stats.passes = m_stats.draws = m_stats.copies = m_stats.clears = m_stats.skipped = 0;
      m_stats.skippedCopySource = m_stats.skippedShaders = m_stats.skippedPipeline = m_stats.skippedDescriptors = 0;
      m_stats.skippedBuffer = m_stats.skippedSampler = m_stats.skippedTarget = m_stats.skippedViewDepth = 0;
      m_stats.always = 0;
      m_stats.dropped = list.passCount;
      return REMIXAPI_ERROR_CODE_SUCCESS; // the setting is off: dropped
    }
    std::vector<Pass> passes;
    passes.reserve(enabled ? list.passCount : always);
    std::lock_guard lock(m_mutex);
    for (uint32_t i = 0; i < list.passCount; ++i) {
      const auto &info = list.passes[i];
      const uint32_t flag = i < flagCount ? flags[i] : 0;
      Pass pass;
      // The terms take the place of the last two floats the host pushes.
      if ((flag & REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT) &&
          (info.kind != REMIXAPI_HOST_PASS_DRAW_EXT || info.pushConstantBytes < 8))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      if (!enabled && !(flag & REMIXAPI_HOST_PASS_ALWAYS_EXT)) {
        ++dropped;
        continue;
      }
      if (const auto status = copyPass(info, flag, pass); status != REMIXAPI_ERROR_CODE_SUCCESS)
        return status;
      passes.push_back(std::move(pass));
    }
    // REMIXAPI_HOST_PASS_KEPT_EXT: what the list before this one wrote into
    // host targets, had no frame replayed it (it holds what the one before it
    // kept in turn). Up to a count: a host that submits for long without a
    // frame (loading) keeps its earliest passes, a target's first contents.
    if (!m_pendingRecorded) {
      constexpr size_t kKept = 4096;
      std::vector<Pass> kept;
      for (auto &old : m_pending)
        if (old.info.target && old.info.target < REMIXAPI_HOST_TARGET_RESERVED_EXT && kept.size() < kKept)
          kept.push_back(std::move(old));
      if (!kept.empty()) {
        kept.insert(kept.end(), std::make_move_iterator(passes.begin()), std::make_move_iterator(passes.end()));
        passes = std::move(kept);
      }
    }
    m_pending = std::move(passes);
    m_pendingRecorded = false;
    // The frame's counts: what record() runs of this submission (nothing, when
    // it is empty or the frame skips the passes).
    m_stats.passes = m_stats.draws = m_stats.copies = m_stats.clears = m_stats.skipped = 0;
    m_stats.skippedCopySource = m_stats.skippedShaders = m_stats.skippedPipeline = m_stats.skippedDescriptors = 0;
    m_stats.skippedBuffer = m_stats.skippedSampler = m_stats.skippedTarget = m_stats.skippedViewDepth = 0;
    m_stats.always = always;
    m_stats.dropped = dropped;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode HostPasses::prepare(const remixapi_HostPassListEXT *list, remixapi_Bool &ready) {
    std::lock_guard lock(m_mutex);
    if (list && list->passCount) {
      const uint32_t *flags = nullptr;
      uint32_t flagCount = 0;
      if (!list->passes || list->passCount > 1024 - m_prepared.size() || !listFlags(*list, flags, flagCount))
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      std::vector<Pass> added(list->passCount);
      for (uint32_t i = 0; i < list->passCount; ++i) {
        const auto &info = list->passes[i];
        if (info.kind != REMIXAPI_HOST_PASS_DRAW_EXT || info.target)
          return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
        if (const auto status = copyPass(info, i < flagCount ? flags[i] : 0, added[i]);
            status != REMIXAPI_ERROR_CODE_SUCCESS)
          return status;
      }
      m_prepared.insert(m_prepared.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
#if !defined(REMIX_METAL) // Metal compiles a pass's pipeline where it is first drawn, and waits for it
      m_preparedReady = false;
#endif
    }
    ready = m_preparedReady;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode HostPasses::updateTarget(remixapi_HostTargetHandleEXT target, uint32_t width, uint32_t height,
                                              uint32_t format, const void *pixels, uint64_t bytes, uint32_t depth) {
    // 8-bit UNORM and 16/32-bit float textures (LUTs, noise, impulse-response tables).
    uint64_t texel = 0;
    switch (format) {
      case formatRgba8:
      case formatBgra8:
      case VK_FORMAT_R32_SFLOAT:
      case VK_FORMAT_R16G16_SFLOAT:
        texel = 4;
        break;
      case VK_FORMAT_R16_SFLOAT:
        texel = 2;
        break;
      case formatRgba16f:
      case VK_FORMAT_R32G32_SFLOAT:
        texel = 8;
        break;
      case VK_FORMAT_R32G32B32A32_SFLOAT:
        texel = 16;
        break;
      default:
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    if (!target || target >= REMIXAPI_HOST_TARGET_RESERVED_EXT || !width || !height || !depth || width > 16384 ||
        height > 16384 || depth > 2048 || bytes != uint64_t(width) * height * depth * texel)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    // Kept while the setting is off too: passes flagged
    // REMIXAPI_HOST_PASS_ALWAYS_EXT sample them (a host keeps its other work
    // for when the setting is on).
    Upload upload{target, format, width, height, depth, {}};
    upload.pixels.assign(static_cast<const uint8_t *>(pixels), static_cast<const uint8_t *>(pixels) + bytes);
    std::lock_guard lock(m_mutex);
    for (auto &existing : m_uploads) // the latest contents count
      if (existing.target == target) {
        existing = std::move(upload);
        return REMIXAPI_ERROR_CODE_SUCCESS;
      }
    m_uploads.push_back(std::move(upload));
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  bool HostPasses::pending() const {
#if !defined(REMIX_METAL)
    if (m_begun)
      return true; // beginPaint took the list: record runs the rest of it
#endif
    std::lock_guard lock(m_mutex);
    return !m_pending.empty() || !m_uploads.empty();
  }

  remixapi_HostPassStatisticsEXT HostPasses::statistics() const {
    std::lock_guard lock(m_mutex);
    auto statistics = m_stats;
    // The scene depth and its terms are handed to the Vulkan passes only.
#if defined(REMIX_METAL)
    statistics.passFlags = REMIXAPI_HOST_PASS_ALWAYS_EXT;
#else
    statistics.passFlags = REMIXAPI_HOST_PASS_ALWAYS_EXT | REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT |
                           REMIXAPI_HOST_PASS_SRGB_WRITE_EXT | REMIXAPI_HOST_PASS_KEPT_EXT |
                           REMIXAPI_HOST_PASS_SURFACE_PAINT_EXT | REMIXAPI_HOST_PASS_HUD_EXT;
#endif
    return statistics;
  }

#if !defined(REMIX_METAL)
  HostPasses::Target &HostPasses::target(remixapi_HostTargetHandleEXT handle, VkFormat format, VkExtent2D extent,
                                         uint32_t channels, uint32_t depth) {
    auto &t = m_targets[handle];
    if (t.image && t.depth > 1 && depth == 1)
      return t; // a volume stays one: a pass naming it as its target is skipped
    if (t.image && (t.format != format || t.extent.width != extent.width || t.extent.height != extent.height ||
                    t.channels != channels || t.depth != depth))
      retireTarget(t);
    if (!t.image) {
      t.format = format;
      t.extent = extent;
      t.channels = channels;
      t.depth = depth;
      const bool volume = depth > 1;
      t.initialized = false;
      t.srgbFormat = volume ? VK_FORMAT_UNDEFINED : srgbSibling(format);
      const VkImageCreateInfo image{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    .flags = t.srgbFormat ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : VkImageCreateFlags(0),
                                    .imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                                    .format = format,
                                    .extent = {extent.width, extent.height, depth},
                                    .mipLevels = 1,
                                    .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = VkImageUsageFlags(volume ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT};
      check(vkCreateImage(m_device, &image, nullptr, &t.image));
      VkMemoryRequirements requirements{};
      vkGetImageMemoryRequirements(m_device, t.image, &requirements);
      const VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(m_device, &allocation, nullptr, &t.memory));
      check(vkBindImageMemory(m_device, t.image, t.memory, 0));
      const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                       .image = t.image,
                                       .viewType = volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
                                       .format = format,
                                       .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(m_device, &view, nullptr, &t.view));
      // What passes sample: luminance formats replicate red, alpha-less ones read one.
      const VkComponentSwizzle r = VK_COMPONENT_SWIZZLE_R, one = VK_COMPONENT_SWIZZLE_ONE,
                               same = VK_COMPONENT_SWIZZLE_IDENTITY;
      VkImageViewCreateInfo sampledView = view;
      if (channels == REMIXAPI_HOST_CHANNELS_LUMINANCE_EXT)
        sampledView.components = {r, r, r, one};
      else if (channels == REMIXAPI_HOST_CHANNELS_LUMINANCE_ALPHA_EXT)
        sampledView.components = {r, r, r, same};
      else if (channels == REMIXAPI_HOST_CHANNELS_NO_ALPHA_EXT)
        sampledView.components = {same, same, same, one};
      check(vkCreateImageView(m_device, &sampledView, nullptr, &t.sampled));
      if (t.srgbFormat) {
        VkImageViewCreateInfo srgbView = view;
        srgbView.format = t.srgbFormat;
        check(vkCreateImageView(m_device, &srgbView, nullptr, &t.srgbView));
        sampledView.format = t.srgbFormat;
        check(vkCreateImageView(m_device, &sampledView, nullptr, &t.srgbSampled));
      }
      if (volume) {
        // Sampled only: no render pass or framebuffer. Its use counts from now,
        // or the end of this frame's record would take it as stale and destroy
        // it under the upload just recorded.
        t.lastFrame = m_frame;
        return t;
      }
      t.pass = renderPass(format, VK_FORMAT_UNDEFINED);
      const VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                .renderPass = t.pass,
                                                .attachmentCount = 1,
                                                .pAttachments = &t.view,
                                                .width = extent.width,
                                                .height = extent.height,
                                                .layers = 1};
      check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &t.framebuffer));
      if (t.srgbFormat) {
        // The same pass and framebuffer over the image's sRGB view.
        t.srgbPass = renderPass(t.srgbFormat, VK_FORMAT_UNDEFINED);
        VkFramebufferCreateInfo srgbFramebuffer = framebuffer;
        srgbFramebuffer.renderPass = t.srgbPass;
        srgbFramebuffer.pAttachments = &t.srgbView;
        check(vkCreateFramebuffer(m_device, &srgbFramebuffer, nullptr, &t.srgbFramebuffer));
      }
    }
    t.lastFrame = m_frame;
    return t;
  }

  HostPasses::Target &HostPasses::frameDepth(VkCommandBuffer command, VkExtent2D extent) {
    auto &t = m_targets[REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT];
    if (t.image && (t.extent.width != extent.width || t.extent.height != extent.height)) {
      retireTarget(t);
      // The frame's pass with it attached went with it.
      auto frame = m_targets.find(0);
      if (frame != m_targets.end()) {
        if (frame->second.depthFramebuffer)
          vkDestroyFramebuffer(m_device, frame->second.depthFramebuffer, nullptr);
        frame->second.depthFramebuffer = VK_NULL_HANDLE;
        frame->second.depthPass = VK_NULL_HANDLE;
        if (frame->second.srgbDepthFramebuffer)
          vkDestroyFramebuffer(m_device, frame->second.srgbDepthFramebuffer, nullptr);
        frame->second.srgbDepthFramebuffer = VK_NULL_HANDLE;
        frame->second.srgbDepthPass = VK_NULL_HANDLE;
      }
    }
    if (!t.image) {
      t.format = kFrameDepth;
      t.extent = extent;
      t.initialized = false;
      const VkImageCreateInfo image{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    .imageType = VK_IMAGE_TYPE_2D,
                                    .format = t.format,
                                    .extent = {extent.width, extent.height, 1},
                                    .mipLevels = 1,
                                    .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage =
                                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
      check(vkCreateImage(m_device, &image, nullptr, &t.image));
      VkMemoryRequirements requirements{};
      vkGetImageMemoryRequirements(m_device, t.image, &requirements);
      const VkMemoryAllocateInfo allocation{
          .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
          .allocationSize = requirements.size,
          .memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(m_device, &allocation, nullptr, &t.memory));
      check(vkBindImageMemory(m_device, t.image, t.memory, 0));
      const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                       .image = t.image,
                                       .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                       .format = t.format,
                                       .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(m_device, &view, nullptr, &t.view));
      // Its own pass: depth only, loaded and kept, GENERAL throughout.
      const VkAttachmentDescription attachment{.format = t.format,
                                               .samples = VK_SAMPLE_COUNT_1_BIT,
                                               .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                               .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                               .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                               .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
                                               .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
      const VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_GENERAL};
      const VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                         .pDepthStencilAttachment = &reference};
      const VkSubpassDependency dependencies[] = {
          {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
           VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
           VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, 0},
          {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
           VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0}};
      const VkRenderPassCreateInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                        .attachmentCount = 1,
                                        .pAttachments = &attachment,
                                        .subpassCount = 1,
                                        .pSubpasses = &subpass,
                                        .dependencyCount = 2,
                                        .pDependencies = dependencies};
      check(pipeline::createRenderPass(m_device, &pass, nullptr, &t.pass));
      const VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                .renderPass = t.pass,
                                                .attachmentCount = 1,
                                                .pAttachments = &t.view,
                                                .width = extent.width,
                                                .height = extent.height,
                                                .layers = 1};
      check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &t.framebuffer));
    }
    if (!t.initialized) {
      const VkImageMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                         .srcAccessMask = 0,
                                         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                         .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .image = t.image,
                                         .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &barrier);
      t.initialized = true;
    }
    t.lastFrame = m_frame;
    return t;
  }

  VkRenderPass HostPasses::renderPass(VkFormat color, VkFormat depth) {
    const VkAttachmentDescription attachments[] = {{.format = color,
                                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                    .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                    .finalLayout = VK_IMAGE_LAYOUT_GENERAL},
                                                   {.format = depth,
                                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                    .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                    .finalLayout = VK_IMAGE_LAYOUT_GENERAL}};
    const VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_GENERAL}, depthReference{1, VK_IMAGE_LAYOUT_GENERAL};
    const VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       .colorAttachmentCount = 1,
                                       .pColorAttachments = &colorReference,
                                       .pDepthStencilAttachment = depth ? &depthReference : nullptr};
    const VkSubpassDependency dependencies[] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
         0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         0}};
    const VkRenderPassCreateInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                      .attachmentCount = depth ? 2u : 1u,
                                      .pAttachments = attachments,
                                      .subpassCount = 1,
                                      .pSubpasses = &subpass,
                                      .dependencyCount = 2,
                                      .pDependencies = dependencies};
    VkRenderPass result = VK_NULL_HANDLE;
    check(pipeline::createRenderPass(m_device, &pass, nullptr, &result));
    return result;
  }

  void HostPasses::attachDepth(Target &frame, const Target &depth) {
    if (frame.depthFramebuffer)
      return;
    frame.depthPass = renderPass(frame.format, depth.format);
    const VkImageView views[] = {frame.view, depth.view};
    const VkFramebufferCreateInfo framebuffer{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                              .renderPass = frame.depthPass,
                                              .attachmentCount = 2,
                                              .pAttachments = views,
                                              .width = frame.extent.width,
                                              .height = frame.extent.height,
                                              .layers = 1};
    check(vkCreateFramebuffer(m_device, &framebuffer, nullptr, &frame.depthFramebuffer));
    if (frame.srgbFormat) {
      frame.srgbDepthPass = renderPass(frame.srgbFormat, depth.format);
      const VkImageView srgbViews[] = {frame.srgbView, depth.view};
      VkFramebufferCreateInfo srgbFramebuffer = framebuffer;
      srgbFramebuffer.renderPass = frame.srgbDepthPass;
      srgbFramebuffer.pAttachments = srgbViews;
      check(vkCreateFramebuffer(m_device, &srgbFramebuffer, nullptr, &frame.srgbDepthFramebuffer));
    }
  }

  void HostPasses::retireTarget(Target &t) {
    m_retired.emplace_back(m_frame, t);
    t = {};
  }

  void HostPasses::destroyTarget(Target &t) {
    if (t.framebuffer)
      vkDestroyFramebuffer(m_device, t.framebuffer, nullptr);
    if (t.depthFramebuffer)
      vkDestroyFramebuffer(m_device, t.depthFramebuffer, nullptr);
    if (t.srgbFramebuffer)
      vkDestroyFramebuffer(m_device, t.srgbFramebuffer, nullptr);
    if (t.srgbDepthFramebuffer)
      vkDestroyFramebuffer(m_device, t.srgbDepthFramebuffer, nullptr);
    if (t.srgbView)
      vkDestroyImageView(m_device, t.srgbView, nullptr);
    if (t.srgbSampled)
      vkDestroyImageView(m_device, t.srgbSampled, nullptr);
    if (t.view)
      vkDestroyImageView(m_device, t.view, nullptr);
    if (t.sampled)
      vkDestroyImageView(m_device, t.sampled, nullptr);
    if (t.image)
      vkDestroyImage(m_device, t.image, nullptr);
    if (t.memory)
      vkFreeMemory(m_device, t.memory, nullptr);
    t = {};
  }

  std::pair<std::shared_ptr<HostPasses::Shader>, std::shared_ptr<HostPasses::Shader>>
  HostPasses::shaders(const Pass &pass) const {
    std::lock_guard lock(m_mutex);
    const auto v = m_shaders.find(pass.info.vertexShader), f = m_shaders.find(pass.info.fragmentShader);
    if (v == m_shaders.end() || f == m_shaders.end())
      return {};
    return {v->second, f->second};
  }

  void HostPasses::preparePipelines(VkFormat format) {
    const VkFormat frameFormat = unorm(format);
    std::vector<Pass> prepared;
    {
      std::lock_guard lock(m_mutex);
      m_preparedReady &= m_prepared.empty() || m_preparedFormat == uint32_t(frameFormat);
      if (m_preparedReady)
        return;
      m_preparedFormat = uint32_t(frameFormat);
      prepared = m_prepared;
    }
    bool ready = true;
    for (const auto &pass : prepared) {
      const auto [vertex, fragment] = shaders(pass);
      if (!vertex || !vertex->vertex || fragment->vertex)
        continue;
      const VkFormat srgb = pass.srgbWrite ? srgbSibling(frameFormat) : VK_FORMAT_UNDEFINED;
      const VkRenderPass on =
          renderPass(srgb ? srgb : frameFormat, pass.info.depth ? kFrameDepth : VK_FORMAT_UNDEFINED);
      ready &= pipeline(pass, *vertex, *fragment, layout(*vertex, *fragment), on, false) != VK_NULL_HANDLE;
    }
    std::lock_guard lock(m_mutex);
    m_preparedReady = ready && m_prepared.size() == prepared.size(); // (else the host added some meanwhile)
  }

  const HostPasses::Layout &HostPasses::layout(const Shader &vertex, const Shader &fragment) {
    // Found by the shaders' handles... keyed by the modules, which outlive handles.
    const auto key = std::make_pair(remixapi_HostShaderHandleEXT(uint64_t(vertex.module)),
                                    remixapi_HostShaderHandleEXT(uint64_t(fragment.module)));
    auto found = m_layouts.find(key);
    if (found != m_layouts.end())
      return found->second;
    Layout layout;
    std::map<uint32_t, uint32_t> types; // binding -> type
    for (const auto *shader : {&vertex, &fragment})
      for (const auto &b : shader->bindings)
        types[b.binding] = b.type;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const auto &[binding, type] : types) {
      bindings.push_back(
          {binding, descriptorType(type), 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
      layout.bindings.push_back({binding, type});
    }
    const VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .bindingCount = uint32_t(bindings.size()),
                                              .pBindings = bindings.data()};
    check(pipeline::createDescriptorSetLayout(m_device, &set, nullptr, &layout.set));
    layout.pushBytes = std::max(vertex.pushBytes, fragment.pushBytes);
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, layout.pushBytes};
    const VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                          .setLayoutCount = 1,
                                          .pSetLayouts = &layout.set,
                                          .pushConstantRangeCount = layout.pushBytes ? 1u : 0u,
                                          .pPushConstantRanges = &range};
    check(pipeline::createPipelineLayout(m_device, &info, nullptr, &layout.pipeline));
    return m_layouts.emplace(key, std::move(layout)).first->second;
  }

  VkPipeline HostPasses::pipeline(const Pass &pass, const Shader &vertex, const Shader &fragment, const Layout &layout,
                                  VkRenderPass renderPass, bool depthOnly) {
    const auto &i = pass.info;
    // The key: everything the pipeline is made of (the service interns by
    // content as well; this spares its hashing of the shaders each frame).
    std::string key;
    auto add = [&](const void *data, size_t size) { key.append(static_cast<const char *>(data), size); };
    add(&vertex.module, sizeof(vertex.module));
    add(&fragment.module, sizeof(fragment.module));
    add(&renderPass, sizeof(renderPass));
    add(&i.topology, sizeof(uint32_t) * 9); // topology through colorWriteMask
    add(&i.depth, sizeof(i.depth));
    add(&depthOnly, sizeof(depthOnly));
    for (const auto &v : pass.vertexBindings)
      add(&v.stride, sizeof(v.stride));
    for (const auto &a : pass.attributes)
      add(&a, sizeof(a));
    auto found = m_pipelines.find(key);
    if (found != m_pipelines.end())
      return found->second;
    const VkPipelineShaderStageCreateInfo stages[] = {{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = VK_SHADER_STAGE_VERTEX_BIT,
                                                       .module = vertex.module,
                                                       .pName = "main"},
                                                      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                       .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                                                       .module = fragment.module,
                                                       .pName = "main"}};
    VkVertexInputBindingDescription bindings[kMaxBindings];
    for (uint32_t b = 0; b < pass.vertexBindings.size(); ++b)
      bindings[b] = {b, pass.vertexBindings[b].stride, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[kMaxAttributes];
    for (uint32_t a = 0; a < pass.attributes.size(); ++a)
      attributes[a] = {pass.attributes[a].location, pass.attributes[a].binding, VkFormat(pass.attributes[a].format),
                       pass.attributes[a].offset};
    const VkPipelineVertexInputStateCreateInfo input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = uint32_t(pass.vertexBindings.size()),
        .pVertexBindingDescriptions = bindings,
        .vertexAttributeDescriptionCount = uint32_t(pass.attributes.size()),
        .pVertexAttributeDescriptions = attributes};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = i.topology == 2 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                    : i.topology    ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                                    : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster{.sType =
                                                            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                        .polygonMode = VK_POLYGON_MODE_FILL,
                                                        .cullMode = VK_CULL_MODE_NONE,
                                                        .frontFace = VK_FRONT_FACE_CLOCKWISE,
                                                        .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples{.sType =
                                                           VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                       .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineDepthStencilStateCreateInfo depth{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = i.depth != 0,
        .depthWriteEnable = (i.depth & REMIXAPI_HOST_DEPTH_WRITE_EXT) != 0,
        .depthCompareOp = VkCompareOp(i.depth ? (i.depth & 0xff) - 1 : 0)};
    const VkPipelineColorBlendAttachmentState blend{.blendEnable = i.blendEnable != 0,
                                                    .srcColorBlendFactor = VkBlendFactor(i.srcColorBlend),
                                                    .dstColorBlendFactor = VkBlendFactor(i.dstColorBlend),
                                                    .colorBlendOp = VkBlendOp(i.colorBlendOp),
                                                    .srcAlphaBlendFactor = VkBlendFactor(i.srcAlphaBlend),
                                                    .dstAlphaBlendFactor = VkBlendFactor(i.dstAlphaBlend),
                                                    .alphaBlendOp = VkBlendOp(i.alphaBlendOp),
                                                    .colorWriteMask = i.colorWriteMask & 0xf};
    const VkPipelineColorBlendStateCreateInfo blending{.sType =
                                                           VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                       .attachmentCount = depthOnly ? 0u : 1u,
                                                       .pAttachments = &blend};
    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                   .dynamicStateCount = 2,
                                                   .pDynamicStates = dynamicStates};
    const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                            .stageCount = 2,
                                            .pStages = stages,
                                            .pVertexInputState = &input,
                                            .pInputAssemblyState = &assembly,
                                            .pViewportState = &viewport,
                                            .pRasterizationState = &raster,
                                            .pMultisampleState = &samples,
                                            .pDepthStencilState = &depth,
                                            .pColorBlendState = &blending,
                                            .pDynamicState = &dynamic,
                                            .layout = layout.pipeline,
                                            .renderPass = renderPass};
    VkPipeline result = VK_NULL_HANDLE;
    const auto status = pipeline::createGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
    if (status == VK_NOT_READY)
      return VK_NULL_HANDLE; // compiling: this frame skips the pass
    check(status);
    m_pipelines.emplace(std::move(key), result);
    std::lock_guard lock(m_mutex);
    m_stats.pipelines = uint32_t(m_pipelines.size());
    return result;
  }

  void HostPasses::reserve(Slot &slot, VkDeviceSize bytes) {
    if (slot.buffer && slot.size >= bytes)
      return;
    if (slot.mapped)
      vkUnmapMemory(m_device, slot.memory);
    if (slot.buffer)
      vkDestroyBuffer(m_device, slot.buffer, nullptr);
    if (slot.memory)
      vkFreeMemory(m_device, slot.memory, nullptr);
    slot.buffer = VK_NULL_HANDLE;
    slot.memory = VK_NULL_HANDLE;
    slot.mapped = nullptr;
    slot.size = std::max(bytes + bytes / 2, kSlotMinimum);
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = slot.size,
                                    .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    check(vkCreateBuffer(m_device, &buffer, nullptr, &slot.buffer));
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(m_device, slot.buffer, &requirements);
    const VkMemoryAllocateInfo allocation{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memoryType(requirements.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    check(vkAllocateMemory(m_device, &allocation, nullptr, &slot.memory));
    check(vkBindBufferMemory(m_device, slot.buffer, slot.memory, 0));
    void *mapped = nullptr;
    check(vkMapMemory(m_device, slot.memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    slot.mapped = static_cast<uint8_t *>(mapped);
  }

  VkDeviceSize HostPasses::stage(Slot &slot, const void *data, VkDeviceSize bytes, VkDeviceSize alignment) {
    const VkDeviceSize offset = (slot.used + alignment - 1) / alignment * alignment;
    if (offset + bytes > slot.size)
      throw std::runtime_error("host pass staging overflow");
    std::memcpy(slot.mapped + offset, data, bytes);
    slot.used = offset + bytes;
    return offset;
  }

  void HostPasses::barrier(VkCommandBuffer command, VkImage image, VkImageLayout from, VkImageLayout to,
                           VkAccessFlags source, VkAccessFlags destination, VkPipelineStageFlags sourceStage,
                           VkPipelineStageFlags destinationStage) {
    const VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                 .srcAccessMask = source,
                                 .dstAccessMask = destination,
                                 .oldLayout = from,
                                 .newLayout = to,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = image,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(command, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &b);
  }

  void HostPasses::blit(VkCommandBuffer command, VkImage source, VkExtent2D sourceExtent, const int32_t sourceRect[4],
                        VkImage destination, VkExtent2D destinationExtent, const int32_t targetRect[4], bool linear) {
    auto offsets = [](const int32_t rect[4], VkExtent2D extent, VkOffset3D out[2]) {
      if (rect[2] == 0) {
        out[0] = {0, 0, 0};
        out[1] = {int32_t(extent.width), int32_t(extent.height), 1};
      } else {
        out[0] = {rect[0], rect[1], 0};
        out[1] = {rect[0] + rect[2], rect[1] + rect[3], 1};
      }
    };
    VkImageBlit region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                       .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
    offsets(sourceRect, sourceExtent, region.srcOffsets);
    offsets(targetRect, destinationExtent, region.dstOffsets);
    vkCmdBlitImage(command, source, VK_IMAGE_LAYOUT_GENERAL, destination, VK_IMAGE_LAYOUT_GENERAL, 1, &region,
                   linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
  }

  void HostPasses::addEdgePasses(std::vector<Pass> &passes, VkExtent2D extent) {
    // The runs: the host's depth-tested draws on the frame, up to a pass that
    // writes the frame otherwise (a screen-space effect: its changes are not
    // boundaries to smooth, and every pixel it touched would count as one).
    // Passes on other targets between them stay in the run.
    struct Run {
      size_t first, last;
    };
    std::vector<Run> runs;
    bool open = false;
    for (size_t p = 0; p < passes.size(); ++p) {
      const auto &i = passes[p].info;
      if (i.target)
        continue;
      if (i.kind == REMIXAPI_HOST_PASS_DRAW_EXT && i.depth) {
        if (open)
          runs.back().last = p;
        else if (runs.size() < kMaxEdgeRuns) {
          runs.push_back({p, p});
          open = true;
        }
      } else {
        open = false;
      }
    }
    if (runs.empty())
      return;
    if (!m_edgeVertex && !m_edgeFailed) {
      auto make = [&](const uint32_t *code, size_t bytes, bool vertex, uint32_t samplers) {
        auto shader = std::make_shared<Shader>();
        shader->vertex = vertex;
        shader->code.assign(code, code + bytes / 4);
        for (uint32_t b = 0; b < samplers; ++b)
          shader->bindings.push_back({b, REMIXAPI_HOST_BINDING_SAMPLER_EXT});
        if (!createModule(*shader))
          m_edgeFailed = true;
        return shader;
      };
      auto vertex = make(upscale::vertShader, sizeof(upscale::vertShader), true, 0);
      auto mask = make(upscale::hostEdgeMaskShader, sizeof(upscale::hostEdgeMaskShader), false, 2);
      auto resolve = make(upscale::hostEdgeShader, sizeof(upscale::hostEdgeShader), false, 3);
      if (!m_edgeFailed) {
        m_edgeVertex = std::move(vertex);
        m_edgeMask = std::move(mask);
        m_edgeResolve = std::move(resolve);
      }
    }
    if (!m_edgeVertex)
      return;
    auto copy = [&](uint8_t edge, remixapi_HostTargetHandleEXT source, remixapi_HostTargetHandleEXT target) {
      Pass pass;
      pass.edge = edge;
      pass.info.kind = REMIXAPI_HOST_PASS_COPY_EXT;
      pass.info.source = source;
      pass.info.target = target;
      pass.info.targetWidth = extent.width; // the frame's size and (targetFormat 0) format
      pass.info.targetHeight = extent.height;
      return pass;
    };
    auto draw = [&](uint8_t edge, remixapi_HostTargetHandleEXT target, VkFormat format,
                    std::initializer_list<remixapi_HostPassSamplerEXT> samplers) {
      Pass pass;
      pass.edge = edge;
      pass.info.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
      pass.info.target = target;
      pass.info.targetWidth = extent.width;
      pass.info.targetHeight = extent.height;
      pass.info.targetFormat = uint32_t(format);
      pass.info.colorWriteMask = 0xf;
      pass.samplers = samplers;
      pass.indices = {0, 1, 2}; // the fullscreen triangle, from the vertex index
      return pass;
    };
    std::vector<Pass> result;
    result.reserve(passes.size() + runs.size() * 4);
    size_t run = 0;
    for (size_t p = 0; p < passes.size(); ++p) {
      if (run < runs.size() && p == runs[run].first)
        result.push_back(copy(kEdgeCopy, 0, kEdgeBefore));
      result.push_back(std::move(passes[p]));
      if (run < runs.size() && p == runs[run].last) {
        result.push_back(
            draw(kEdgeMaskDraw, kEdgeMask, VK_FORMAT_R8_UNORM, {{0, kEdgeBefore, 0, 1, 1}, {1, 0, 0, 1, 1}}));
        result.push_back(draw(kEdgeResolve, kEdgeSmoothed, VK_FORMAT_UNDEFINED,
                              {{0, kEdgeMask, 1, 1, 1}, {1, kEdgeBefore, 0, 1, 1}, {2, 0, 0, 1, 1}}));
        result.push_back(copy(kEdgeCopyBack, kEdgeSmoothed, 0));
        ++run;
      }
    }
    passes = std::move(result);
  }

  bool HostPasses::wantsSceneDepth() {
    std::lock_guard lock(m_mutex);
    for (const auto &pass : m_pending)
      for (const auto &s : pass.samplers)
        if (s.target == REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT)
          return true;
    return false;
  }

  HostPasses::Replayed HostPasses::replay(VkCommandBuffer command, Slot &slot, const std::vector<Pass> &passes,
                                          const Replay &into) {
    Target *const frame = into.frame;
    const VkFormat frameFormat = into.frameFormat;
    const VkExtent2D extent = into.extent;
    const ViewImages &view = into.view;
    const VkDescriptorImageInfo sceneDepth = into.sceneDepth;
    const float *const sceneDepthTerms = into.sceneDepthTerms;
    bool frameWritten = false;
    auto between = [&] { // every image of this module is in GENERAL layout: one barrier covers any order
      const VkMemoryBarrier memory{
          .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = all, .dstAccessMask = all};
      vkCmdPipelineBarrier(command, everything, everything, 0, 1, &memory, 0, nullptr, 0, nullptr);
    };
    // The draw on the frame whose render pass is still open: those that follow
    // it draw on in it where they can, without a barrier between them (a HUD is
    // hundreds of them).
    const Pass *open = nullptr;
    auto close = [&] {
      if (open)
        vkCmdEndRenderPass(command);
      open = nullptr;
    };
    // The runtime's own passes (edge smoothing) stay out of the host's counts.
    const Pass *current = nullptr;
    uint32_t draws = 0;
    auto skip = [&](uint32_t &reason) {
      if (current->edge)
        return;
      ++m_stats.skipped;
      ++reason;
    };
    auto count = [&](uint32_t &kind) {
      if (!current->edge)
        ++kind;
    };
    uint8_t edgeStage = 0; // the last of a run's edge passes that ran
    auto ensure = [&](remixapi_HostTargetHandleEXT handle, const remixapi_HostPassEXT &info) -> Target & {
      if (!handle)
        return *frame;
      if (into.jitter)
        return m_targets.at(handle); // beginPaint's
      auto &t = target(handle, info.targetFormat ? VkFormat(info.targetFormat) : frameFormat,
                       {info.targetWidth, info.targetHeight}, info.targetChannels);
      if (!t.initialized) {
        barrier(command, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, all, everything, everything);
        t.initialized = true;
      }
      t.lastFrame = m_frame;
      return t;
    };
    for (const auto &pass : passes) {
      const auto &i = pass.info;
      current = &pass;
      if (pass.edge) {
        if (pass.edge == kEdgeCopy)
          edgeStage = 0;
        if (pass.edge != edgeStage + 1)
          continue;
      }
      const bool joins = open && sharesRenderPass(*open, pass);
      if (!joins) {
        close();
        between();
      }
      if (i.kind == REMIXAPI_HOST_PASS_CLEAR_EXT && i.target == REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT) {
        auto &t = frameDepth(command, extent);
        const VkClearDepthStencilValue value{i.clearColor[0], 0};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(command, t.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
        ++m_stats.clears;
        continue;
      }
      if (i.kind == REMIXAPI_HOST_PASS_CLEAR_EXT) {
        auto &t = ensure(i.target, i);
        const VkClearColorValue color{{i.clearColor[0], i.clearColor[1], i.clearColor[2], i.clearColor[3]}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(command, t.image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
        frameWritten |= !i.target;
        ++m_stats.clears;
        continue;
      }
      if (i.kind == REMIXAPI_HOST_PASS_COPY_EXT) {
        auto &t = ensure(i.target, i);
        auto source = m_targets.find(i.source);
        if (source == m_targets.end() || !source->second.initialized || !fits(i.sourceRect, source->second.extent) ||
            !fits(i.targetRect, t.extent)) {
          skip(m_stats.skippedCopySource);
          continue;
        }
        source->second.lastFrame = m_frame;
        blit(command, source->second.image, source->second.extent, i.sourceRect, t.image, t.extent, i.targetRect,
             i.linear != 0);
        frameWritten |= !i.target;
        count(m_stats.copies);
        if (pass.edge)
          edgeStage = pass.edge;
        continue;
      }
      // A draw.
      std::shared_ptr<Shader> vertex, fragment;
      if (pass.edge) {
        vertex = m_edgeVertex;
        fragment = pass.edge == kEdgeMaskDraw ? m_edgeMask : m_edgeResolve;
      } else {
        std::tie(vertex, fragment) = shaders(pass);
      }
      if (!vertex || !fragment || vertex->stage != VK_SHADER_STAGE_VERTEX_BIT ||
          fragment->stage != VK_SHADER_STAGE_FRAGMENT_BIT) {
        skip(m_stats.skippedShaders);
        continue;
      }
      // A pass that converts the scene's depth, on a frame without its terms.
      if (pass.sceneDepthTerms && !sceneDepthTerms) {
        skip(m_stats.skippedViewDepth);
        continue;
      }
      const bool depthOnly = i.target == REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT;
      auto &t = depthOnly ? frameDepth(command, extent) : ensure(i.target, i);
      if (!t.pass) {
        skip(m_stats.skippedTarget); // a volume: sampled only
        continue;
      }
      // REMIXAPI_HOST_PASS_SRGB_WRITE_EXT, where the target has an sRGB sibling.
      const bool srgbWrite = pass.srgbWrite && !depthOnly && t.srgbPass;
      VkRenderPass renderPass = srgbWrite ? t.srgbPass : t.pass;
      VkFramebuffer framebuffer = srgbWrite ? t.srgbFramebuffer : t.framebuffer;
      if (!i.target && i.depth) {
        // A depth-tested draw on the frame: against the host's frame depth.
        auto depth = m_targets.find(REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT);
        if (depth == m_targets.end() || !depth->second.initialized) {
          skip(m_stats.skippedTarget);
          continue;
        }
        depth->second.lastFrame = m_frame;
        attachDepth(t, depth->second);
        renderPass = srgbWrite ? t.srgbDepthPass : t.depthPass;
        framebuffer = srgbWrite ? t.srgbDepthFramebuffer : t.depthFramebuffer;
      }
      const auto &l = layout(*vertex, *fragment);
      const VkPipeline p = pipeline(pass, *vertex, *fragment, l, renderPass, depthOnly);
      if (!p) {
        skip(m_stats.skippedPipeline);
        continue;
      }
      // Descriptors: a buffer or sampler for each binding the layout has; the
      // frame and the host's targets as sampled images (GENERAL layout).
      const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                   .descriptorPool = slot.pool,
                                                   .descriptorSetCount = 1,
                                                   .pSetLayouts = &l.set};
      VkDescriptorSet set = VK_NULL_HANDLE;
      if (vkAllocateDescriptorSets(m_device, &allocation, &set) != VK_SUCCESS) {
        skip(m_stats.skippedDescriptors);
        continue;
      }
      std::vector<VkWriteDescriptorSet> writes;
      std::vector<VkDescriptorBufferInfo> bufferInfos;
      std::vector<VkDescriptorImageInfo> imageInfos;
      bufferInfos.reserve(l.bindings.size());
      imageInfos.reserve(l.bindings.size());
      size_t dataOffset = 0;
      std::vector<VkDeviceSize> bufferOffsets(pass.buffers.size());
      for (size_t b = 0; b < pass.buffers.size(); ++b) {
        bufferOffsets[b] = stage(slot, pass.data.data() + dataOffset, pass.buffers[b].bytes, 256);
        dataOffset += pass.buffers[b].bytes;
      }
      const uint8_t *push = pass.data.data() + dataOffset;
      dataOffset += i.pushConstantBytes;
      std::vector<VkDeviceSize> vertexOffsets(pass.vertexBindings.size());
      for (size_t v = 0; v < pass.vertexBindings.size(); ++v) {
        vertexOffsets[v] = stage(slot, pass.data.data() + dataOffset, pass.vertexBindings[v].bytes, 16);
        dataOffset += pass.vertexBindings[v].bytes;
      }
      const VkDeviceSize indexOffset = stage(slot, pass.indices.data(), pass.indices.size() * 4, 4);
      bool complete = true;
      bool scratchReady = false;
      uint32_t *incomplete = &m_stats.skippedBuffer;
      for (const auto &binding : l.bindings) {
        VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                   .dstSet = set,
                                   .dstBinding = binding.binding,
                                   .descriptorCount = 1};
        if (binding.type == REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT) {
          size_t found = pass.buffers.size();
          for (size_t b = 0; b < pass.buffers.size(); ++b)
            if (pass.buffers[b].binding == binding.binding)
              found = b;
          if (found == pass.buffers.size()) {
            complete = false;
            incomplete = &m_stats.skippedBuffer;
            break;
          }
          bufferInfos.push_back({slot.buffer, bufferOffsets[found], pass.buffers[found].bytes});
          write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
          write.pBufferInfo = &bufferInfos.back();
        } else {
          const remixapi_HostPassSamplerEXT *found = nullptr;
          for (const auto &s : pass.samplers)
            if (s.binding == binding.binding)
              found = &s;
          if (!found) {
            complete = false;
            incomplete = &m_stats.skippedSampler;
            break;
          }
          // A D3D11 sampler state (SAMPLER_STATE) names no image; a D3D11
          // texture (SAMPLED_IMAGE) no filtering; a D3D9 sampler (SAMPLER) both.
          const bool image = binding.type != REMIXAPI_HOST_BINDING_SAMPLER_STATE_EXT;
          const bool filtering = binding.type != REMIXAPI_HOST_BINDING_SAMPLED_IMAGE_EXT;
          // REMIXAPI_HOST_SAMPLER_SRGB_EXT: the image's sRGB view, where it has one.
          const bool decode = (found->linear & REMIXAPI_HOST_SAMPLER_SRGB_EXT) != 0;
          auto viewOf = [&](const Target &image) {
            return decode && image.srgbSampled ? image.srgbSampled : image.sampled;
          };
          VkImageView sampled = VK_NULL_HANDLE;
          VkImageLayout sampledLayout = VK_IMAGE_LAYOUT_GENERAL;
          if (image) {
            if (frame)
              sampled = viewOf(*frame);
            if (found->target == REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT) {
              // The renderer's copy of the frame's depth, in its own layout.
              if (!sceneDepth.imageView) {
                complete = false;
                incomplete = &m_stats.skippedViewDepth;
                break;
              }
              sampled = sceneDepth.imageView;
              sampledLayout = sceneDepth.imageLayout;
            } else if (found->target >= kOwnTargets) {
              // Edge smoothing's: this module's, as the host's below.
              auto it = m_targets.find(found->target);
              if (it == m_targets.end() || !it->second.initialized) {
                complete = false;
                incomplete = &m_stats.skippedTarget;
                break;
              }
              sampled = viewOf(it->second);
            } else if (found->target >= REMIXAPI_HOST_TARGET_RESERVED_EXT) {
              // The runtime's own images, when the frame has them.
              const VkImageView own = found->target == REMIXAPI_HOST_TARGET_VIEW_DEPTH_EXT ? view.depth
                                      : found->target == REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT
                                          ? view.opaqueDepth
                                          : view.transmittance;
              if (!own) {
                complete = false;
                incomplete = &m_stats.skippedViewDepth;
                break;
              }
              sampled = own;
            } else if (found->target) {
              auto it = m_targets.find(found->target);
              if (it == m_targets.end() || !it->second.initialized) {
                complete = false;
                incomplete = &m_stats.skippedTarget;
                break;
              }
              it->second.lastFrame = m_frame;
              if (found->target == i.target) {
                // Sampling a render target while drawing into the same target:
                // copy to kScratch first to avoid a Vulkan read-write feedback hazard.
                auto &scratch = target(kScratch, it->second.format, it->second.extent, it->second.channels);
                if (!scratch.initialized) {
                  barrier(command, scratch.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, all,
                          everything, everything);
                  scratch.initialized = true;
                }
                if (!scratchReady) {
                  const int32_t whole[4] = {};
                  blit(command, it->second.image, it->second.extent, whole, scratch.image, it->second.extent, whole,
                       false);
                  between();
                  scratchReady = true;
                }
                sampled = viewOf(scratch);
              } else {
                sampled = viewOf(it->second);
              }
            } else if (!frame) {
              complete = false; // painting: there is no frame yet
              incomplete = &m_stats.skippedTarget;
              break;
            } else if (!i.target) {
              // Sampling the frame while drawing it: through a copy of it.
              auto &scratch = target(kScratch, frameFormat, extent, 0);
              if (!scratch.initialized) {
                barrier(command, scratch.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, all, everything,
                        everything);
                scratch.initialized = true;
              }
              if (!scratchReady) {
                const int32_t whole[4] = {};
                blit(command, frame->image, extent, whole, scratch.image, extent, whole, false);
                between();
                scratchReady = true;
              }
              sampled = viewOf(scratch);
            }
          }
          const VkSamplerAddressMode modes[] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
          const VkSamplerCreateInfo samplerInfo{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                                .magFilter = (found->linear & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                                .minFilter = (found->linear & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                                .addressModeU = modes[found->addressU < 4 ? found->addressU : 1],
                                                .addressModeV = modes[found->addressV < 4 ? found->addressV : 1],
                                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                .maxLod = VK_LOD_CLAMP_NONE,
                                                .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK};
          VkSampler sampler = VK_NULL_HANDLE;
          if (filtering)
            check(pipeline::createSampler(m_device, &samplerInfo, nullptr, &sampler));
          imageInfos.push_back({sampler, sampled, image ? sampledLayout : VK_IMAGE_LAYOUT_UNDEFINED});
          write.descriptorType = descriptorType(binding.type);
          write.pImageInfo = &imageInfos.back();
        }
        writes.push_back(write);
      }
      if (!complete) {
        skip(*incomplete);
        continue;
      }
      vkUpdateDescriptorSets(m_device, uint32_t(writes.size()), writes.data(), 0, nullptr);
      const VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                        .renderPass = renderPass,
                                        .framebuffer = framebuffer,
                                        .renderArea = {{0, 0}, t.extent}};
      if (!joins)
        vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
      // D3D9's viewport: y down (a negative height flips it) with pixel
      // centres half a pixel before Vulkan's, so the host's geometry shifts by
      // half a pixel (a little less, as DXVK does, to keep edges off centres).
      const float vx = i.viewport[2] ? float(i.viewport[0]) : 0.f, vy = i.viewport[2] ? float(i.viewport[1]) : 0.f;
      const float vw = i.viewport[2] ? float(i.viewport[2]) : float(t.extent.width);
      const float vh = i.viewport[2] ? float(i.viewport[3]) : float(t.extent.height);
      constexpr float half = .5f - 1.f / 128;
      // Paint lies where the tracer's camera rays, offset by the jitter, meet
      // the surfaces (gbuffer.vert).
      const float left = vx + (into.jitter ? -into.jitter[0] : half);
      const float top = vy + (into.jitter ? -into.jitter[1] : half);
      const VkViewport viewport{left, top + vh, vw, -vh, 0, 1};
      vkCmdSetViewport(command, 0, 1, &viewport);
      VkRect2D scissor{{0, 0}, t.extent};
      if (i.scissor[2] && fits(i.scissor, t.extent))
        scissor = {{i.scissor[0], i.scissor[1]}, {uint32_t(i.scissor[2]), uint32_t(i.scissor[3])}};
      vkCmdSetScissor(command, 0, 1, &scissor);
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, l.pipeline, 0, 1, &set, 0, nullptr);
      if (l.pushBytes) {
        uint8_t block[128] = {};
        std::memcpy(block, push, std::min<uint32_t>(i.pushConstantBytes, l.pushBytes));
        // REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT: this frame's, over the
        // pass's last two floats.
        if (pass.sceneDepthTerms && i.pushConstantBytes >= 8 && i.pushConstantBytes <= l.pushBytes)
          std::memcpy(block + i.pushConstantBytes - 8, sceneDepthTerms, 8);
        vkCmdPushConstants(command, l.pipeline, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           l.pushBytes, block);
      }
      for (uint32_t v = 0; v < pass.vertexBindings.size(); ++v)
        vkCmdBindVertexBuffers(command, v, 1, &slot.buffer, &vertexOffsets[v]);
      vkCmdBindIndexBuffer(command, slot.buffer, indexOffset, VK_INDEX_TYPE_UINT32);
      vkCmdDrawIndexed(command, uint32_t(pass.indices.size()), 1, 0, 0, 0);
      open = &pass;
      if (i.target)
        close();
      frameWritten |= !i.target;
      count(m_stats.draws);
      ++draws;
      if (pass.edge)
        edgeStage = pass.edge;
    }
    close();
    between();
    return {frameWritten, draws};
  }

  HostPasses::Frame HostPasses::begin(VkCommandBuffer command, uint32_t slotIndex) {
    Frame result;
    result.slot = slotIndex;
    auto &passes = result.passes;
    std::vector<Upload> uploads;
    {
      std::lock_guard lock(m_mutex);
      // The host's latest list, kept for the frames that come before its next
      // one (presentation runs on its own thread: a frame recorded between two
      // submissions drew none of the passes, and the effect flickered). The
      // host submits every frame, an empty list when it has no passes.
      passes = m_pending;
      m_pendingRecorded = true;
      uploads = std::move(m_uploads);
      m_uploads.clear();
      m_stats.passes = uint32_t(passes.size());
    }
    if (passes.empty() && uploads.empty())
      return result;
    ++m_frame;
    auto &slot = m_slots[slotIndex];
    // The frame's staging: every pass's bytes, aligned for uniform buffers.
    VkDeviceSize bytes = 0;
    for (const auto &pass : passes)
      bytes +=
          pass.data.size() + pass.indices.size() * 4 + 256 * (pass.buffers.size() + pass.vertexBindings.size() + 2);
    for (const auto &upload : uploads)
      bytes += upload.pixels.size() + 256;
    bytes += 2 * kMaxEdgeRuns * 2 * 1024; // the indices of edge smoothing's draws, which each record adds
    reserve(slot, bytes);
    slot.used = 0;
    // The host's texture contents first: into their targets, through staging.
    for (const auto &upload : uploads) {
      auto &t = target(upload.target, VkFormat(upload.format), {upload.width, upload.height}, 0, upload.depth);
      barrier(command, t.image, t.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_GENERAL, all, VK_ACCESS_TRANSFER_WRITE_BIT, everything, VK_PIPELINE_STAGE_TRANSFER_BIT);
      t.initialized = true;
      const VkBufferImageCopy region{.bufferOffset = stage(slot, upload.pixels.data(), upload.pixels.size(), 16),
                                     .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                     .imageExtent = {upload.width, upload.height, upload.depth}};
      vkCmdCopyBufferToImage(command, slot.buffer, t.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    if (!slot.pool) {
      const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2048},
                                            {VK_DESCRIPTOR_TYPE_SAMPLER, 2048}};
      const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                            .maxSets = 1024,
                                            .poolSizeCount = 4,
                                            .pPoolSizes = sizes};
      check(vkCreateDescriptorPool(m_device, &pool, nullptr, &slot.pool));
    }
    check(vkResetDescriptorPool(m_device, slot.pool, 0));
    result.paint =
        takePasses(passes, [](const Pass &pass) { return pass.info.target == REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT; });
    result.hud = takePasses(passes, [](const Pass &pass) { return pass.hud; });
    return result;
  }

  VkImageView HostPasses::beginPaint(VkCommandBuffer command, uint32_t slotIndex, VkExtent2D extent) {
    m_begun.reset();
    {
      std::lock_guard lock(m_mutex);
      if (std::none_of(m_pending.begin(), m_pending.end(),
                       [](const Pass &pass) { return pass.info.target == REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT; }))
        return VK_NULL_HANDLE;
    }
    m_begun = begin(command, slotIndex);
    auto &t = target(REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT, VK_FORMAT_R8G8B8A8_UNORM, extent, 0);
    if (!t.initialized) {
      barrier(command, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, all, everything, everything);
      t.initialized = true;
    }
    return t.view;
  }

  bool HostPasses::recordPaint(VkCommandBuffer command, VkImageView opaqueDepth, const float jitter[2]) {
    const auto found = m_targets.find(REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT);
    if (!m_begun || m_begun->paint.empty() || found == m_targets.end() || !found->second.image)
      return false;
    auto &t = found->second;
    barrier(command, t.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, all, VK_ACCESS_TRANSFER_WRITE_BIT,
            everything, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue white{{1, 1, 1, 1}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(command, t.image, VK_IMAGE_LAYOUT_GENERAL, &white, 1, &range);
    Replay painting;
    painting.extent = t.extent;
    painting.view.opaqueDepth = opaqueDepth;
    painting.jitter = jitter;
    const auto paint = std::move(m_begun->paint);
    m_begun->paint.clear();
    return replay(command, m_slots[m_begun->slot], paint, painting).draws != 0;
  }

  void HostPasses::record(VkCommandBuffer command, uint32_t slotIndex, VkImage image, VkFormat format,
                          VkExtent2D extent, VkImageLayout imageLayout, const ViewImages &view,
                          VkDescriptorImageInfo sceneDepth, const float *sceneDepthTerms, bool hud) {
    if (!m_begun)
      m_begun = begin(command, slotIndex);
    auto passes = std::move(hud ? m_begun->hud : m_begun->passes);
    // Not a path-traced frame: there is no surface to paint.
    m_stats.skipped += uint32_t(m_begun->paint.size());
    m_stats.skippedViewDepth += uint32_t(m_begun->paint.size());
    m_begun->paint.clear();
    if (!passes.empty()) {
      if (m_edgeSmoothing)
        addEdgePasses(passes, extent);
      // The frame, raw, in the swapchain's channel order.
      const VkFormat frameFormat = unorm(format);
      auto &frame = target(0, frameFormat, extent, 0);
      barrier(command, image, imageLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, all, VK_ACCESS_TRANSFER_READ_BIT,
              everything, VK_PIPELINE_STAGE_TRANSFER_BIT);
      barrier(command, frame.image, frame.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_GENERAL, all, VK_ACCESS_TRANSFER_WRITE_BIT, everything, VK_PIPELINE_STAGE_TRANSFER_BIT);
      frame.initialized = true;
      const VkImageCopy copy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                             .extent = {extent.width, extent.height, 1}};
      vkCmdCopyImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.image, VK_IMAGE_LAYOUT_GENERAL, 1,
                     &copy);
      const Replay whole{&frame, frameFormat, extent, view, sceneDepth, sceneDepthTerms};
      const bool frameWritten = replay(command, m_slots[m_begun->slot], passes, whole).frameWritten;
      // The frame back, if a pass wrote it; the swapchain image to its layout.
      if (frameWritten) {
        barrier(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImage(command, frame.image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                       &copy);
        barrier(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, imageLayout, VK_ACCESS_TRANSFER_WRITE_BIT, all,
                VK_PIPELINE_STAGE_TRANSFER_BIT, everything);
      } else {
        barrier(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, imageLayout, VK_ACCESS_TRANSFER_READ_BIT, all,
                VK_PIPELINE_STAGE_TRANSFER_BIT, everything);
      }
    }
    if (!hud)
      return; // the HUD's passes follow, later in the frame
    m_begun.reset();
    // Replaced targets once no frame in flight can use them (each recorded
    // frame waits for its slot's previous one).
    for (auto it = m_retired.begin(); it != m_retired.end();) {
      if (it->first + gpuFrameCount + 1 <= m_frame) {
        destroyTarget(it->second);
        it = m_retired.erase(it);
      } else
        ++it;
    }
    // Large render targets the host stopped using go after a while; keep small
    // cached data/LUT targets (e.g. FIR tap tables) alive for the session.
    for (auto it = m_targets.begin(); it != m_targets.end();) {
      const bool smallData = uint64_t(it->second.extent.width) * it->second.extent.height <= 65536u &&
                             it->second.depth <= 1;
      if (it->first && !smallData &&
          (it->first < REMIXAPI_HOST_TARGET_RESERVED_EXT || it->first == REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT) &&
          it->second.lastFrame + 600 < m_frame) {
        destroyTarget(it->second);
        it = m_targets.erase(it);
      } else
        ++it;
    }
    std::lock_guard lock(m_mutex);
    m_stats.targets = uint32_t(m_targets.size());
  }
#endif
} // namespace remix
