#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "runtime/texture_link.h"
#include "runtime/runtime.h"

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

namespace remix {
  namespace {
    void check(VkResult result, const std::string &step) {
      if (result != VK_SUCCESS)
        throw std::runtime_error(step + " failed (Vulkan " + std::to_string(int(result)) + ")");
    }
    // Images up to half of this share blocks of it: a device makes only some
    // thousand allocations (maxMemoryAllocationCount), and everything else
    // needs them too.
    constexpr VkDeviceSize sharedBlockBytes = 64ull << 20;
    // The layout Direct3D and Vulkan agree on for a shared image's content.
    constexpr VkImageLayout sharedLayout = VK_IMAGE_LAYOUT_GENERAL;
  } // namespace

  // A device allocation that images are placed in one after another; it goes
  // with the last of them.
  struct LinkedMemory {
    VkDevice device = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0, used = 0;
    uint32_t type = 0;
    ~LinkedMemory() {
      if (memory)
        vkFreeMemory(device, memory, nullptr);
    }
  };

  // Under LinkedImages::mutex.
  static void destroyImage(VkDevice device, scene::LinkedImage &image) {
    if (image.view)
      vkDestroyImageView(device, image.view, nullptr);
    if (image.image)
      vkDestroyImage(device, image.image, nullptr);
    image.view = VK_NULL_HANDLE;
    image.image = VK_NULL_HANDLE;
    image.memory.reset();
  }
  scene::LinkedImage::~LinkedImage() {
    if (!owner)
      return;
    std::lock_guard lock(owner->mutex);
    if (owner->images.erase(this))
      destroyImage(owner->device, *this);
  }
  void LinkedImages::close() {
    std::lock_guard lock(mutex);
    for (auto *image : images)
      destroyImage(device, *image);
    images.clear();
  }

  // One shared surface with its fence, and the buffer its texels pass through.
  // (A buffer, not vkCmdCopyImage: with one in between, mips narrower than a
  // compressed block are plainly defined.)
  struct TextureLinks::Link {
    VkDevice device = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0, texelBytes = 0;
    VkImage surface = VK_NULL_HANDLE;
    VkDeviceMemory surfaceMemory = VK_NULL_HANDLE;
    VkSemaphore fence = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
    VkDeviceSize bufferBytes = 0;
    uint64_t lastSignal = 0;
    ~Link() {
      if (buffer)
        vkDestroyBuffer(device, buffer, nullptr);
      if (bufferMemory)
        vkFreeMemory(device, bufferMemory, nullptr);
      if (surface)
        vkDestroyImage(device, surface, nullptr);
      if (surfaceMemory)
        vkFreeMemory(device, surfaceMemory, nullptr);
      if (fence)
        vkDestroySemaphore(device, fence, nullptr);
    }
  };

  TextureLinks::TextureLinks(const Queue &queue) : m_queue(queue), m_images(std::make_shared<LinkedImages>()) {
    m_images->device = queue.device;
    vkGetPhysicalDeviceMemoryProperties(queue.physical, &m_memory);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool.queueFamilyIndex = queue.family;
    check(vkCreateCommandPool(queue.device, &pool, nullptr, &m_pool), "the texture link's command pool");
  }

  TextureLinks::~TextureLinks() {
    for (auto &submission : m_submissions)
      vkDestroyFence(m_queue.device, submission->done, nullptr);
    m_submissions.clear();
    m_links.clear();
    m_images->close();
    vkDestroyCommandPool(m_queue.device, m_pool, nullptr);
  }

  void TextureLinks::finish() {
    const auto signal =
        reinterpret_cast<PFN_vkSignalSemaphore>(vkGetDeviceProcAddr(m_queue.device, "vkSignalSemaphore"));
    const auto counter = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(
        vkGetDeviceProcAddr(m_queue.device, "vkGetSemaphoreCounterValue"));
    for (auto &submission : m_submissions) {
      if (!submission->pending ||
          vkWaitForFences(m_queue.device, 1, &submission->done, VK_TRUE, 1000000000) != VK_TIMEOUT)
        continue;
      uint64_t value = 0;
      if (!signal || !counter || counter(m_queue.device, submission->link->fence, &value) != VK_SUCCESS ||
          value >= submission->waitValue)
        continue;
      SDL_Log("OpenRemix texture link: the host never signalled %llu; its copy goes on without it",
              (unsigned long long)submission->waitValue);
      VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
      info.semaphore = submission->link->fence;
      info.value = submission->waitValue;
      signal(m_queue.device, &info);
    }
  }

  uint32_t TextureLinks::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const {
    for (const auto flags : {wanted, VkMemoryPropertyFlags(0)})
      for (uint32_t i = 0; i < m_memory.memoryTypeCount; ++i)
        if ((bits & 1u << i) && (m_memory.memoryTypes[i].propertyFlags & flags) == flags)
          return i;
    throw std::runtime_error("no memory type fits");
  }

  remixapi_TextureLinkHandle TextureLinks::open(const remixapi_TextureLinkInfoEXT &info) {
#if defined(_WIN32)
    if (std::any_of(info.adapterLuid, info.adapterLuid + 8, [](uint8_t b) { return b != 0; })) {
      VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
      vkGetPhysicalDeviceProperties2(m_queue.physical, &properties);
      if (identity.deviceLUIDValid && std::memcmp(identity.deviceLUID, info.adapterLuid, 8))
        throw std::runtime_error(std::string("the host draws on another graphics card than ") +
                                 properties.properties.deviceName);
    }
    VkFormat format = VK_FORMAT_UNDEFINED;
    switch (info.surfaceFormat) {
    case REMIXAPI_TEXTURE_LINK_R32G32B32A32_UINT_EXT:
      format = VK_FORMAT_R32G32B32A32_UINT;
      break;
    case REMIXAPI_TEXTURE_LINK_R16G16B16A16_FLOAT_EXT:
      format = VK_FORMAT_R16G16B16A16_SFLOAT;
      break;
    case REMIXAPI_TEXTURE_LINK_R16G16B16A16_UINT_EXT:
      format = VK_FORMAT_R16G16B16A16_UINT;
      break;
    case REMIXAPI_TEXTURE_LINK_R8G8B8A8_UNORM_EXT:
      format = VK_FORMAT_R8G8B8A8_UNORM;
      break;
    case REMIXAPI_TEXTURE_LINK_B8G8R8A8_UNORM_EXT:
      format = VK_FORMAT_B8G8R8A8_UNORM;
      break;
    default:
      throw std::runtime_error("the surface's format");
    }
    auto link = std::make_shared<Link>();
    link->device = m_queue.device;
    link->width = info.width;
    link->height = info.height;
    link->texelBytes = scene::linkSurfaceBytes(info.surfaceFormat);

    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {info.width, info.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    // As the host's bind flags: render target and shader resource.
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    {
      VkPhysicalDeviceExternalImageFormatInfo handle{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
      handle.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
      VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &handle};
      query.format = image.format;
      query.type = image.imageType;
      query.tiling = image.tiling;
      query.usage = image.usage;
      VkExternalImageFormatProperties support{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
      VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &support};
      if (vkGetPhysicalDeviceImageFormatProperties2(m_queue.physical, &query, &properties) != VK_SUCCESS ||
          !(support.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
        throw std::runtime_error("the driver cannot open a Direct3D texture of DXGI format " +
                                 std::to_string(info.surfaceFormat));
      const auto &most = properties.imageFormatProperties.maxExtent;
      if (info.width > most.width || info.height > most.height)
        throw std::runtime_error("the surface is larger than the driver allows");
    }
    check(vkCreateImage(m_queue.device, &image, nullptr, &link->surface), "the surface's image");
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(m_queue.device, link->surface, &need);
    uint32_t bits = need.memoryTypeBits;
    const auto handleTypes = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
        vkGetDeviceProcAddr(m_queue.device, "vkGetMemoryWin32HandlePropertiesKHR"));
    VkMemoryWin32HandlePropertiesKHR allowed{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    // A driver may not answer for a handle it can open: then the image's types.
    if (handleTypes &&
        handleTypes(m_queue.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, info.surface, &allowed) ==
            VK_SUCCESS &&
        (bits & allowed.memoryTypeBits))
      bits &= allowed.memoryTypeBits;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = link->surface;
    VkImportMemoryWin32HandleInfoKHR memory{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dedicated};
    memory.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    memory.handle = info.surface;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &memory};
    allocate.allocationSize = need.size;
    allocate.memoryTypeIndex = memoryType(bits, 0);
    check(vkAllocateMemory(m_queue.device, &allocate, nullptr, &link->surfaceMemory),
          "opening the surface (is it a shared NT handle of this format and size, from the same card?)");
    check(vkBindImageMemory(m_queue.device, link->surface, link->surfaceMemory, 0), "binding the surface's memory");

    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    check(vkCreateSemaphore(m_queue.device, &semaphore, nullptr, &link->fence), "the fence's semaphore");
    const auto importFence = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
        vkGetDeviceProcAddr(m_queue.device, "vkImportSemaphoreWin32HandleKHR"));
    if (!importFence)
      throw std::runtime_error("the driver cannot open a shared fence");
    VkImportSemaphoreWin32HandleInfoKHR fence{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    fence.semaphore = link->fence;
    fence.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    fence.handle = info.fence;
    check(importFence(m_queue.device, &fence), "opening the shared fence");

    // Every texel of the surface, and room for each mip's rounded start.
    link->bufferBytes = VkDeviceSize(info.width) * info.height * link->texelBytes + 32 * 16;
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = link->bufferBytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check(vkCreateBuffer(m_queue.device, &buffer, nullptr, &link->buffer), "the link's buffer");
    vkGetBufferMemoryRequirements(m_queue.device, link->buffer, &need);
    VkMemoryAllocateInfo plain{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    plain.allocationSize = need.size;
    plain.memoryTypeIndex = memoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(m_queue.device, &plain, nullptr, &link->bufferMemory), "the link's buffer memory");
    check(vkBindBufferMemory(m_queue.device, link->buffer, link->bufferMemory, 0), "binding the link's buffer");

    const uint64_t id = ++m_nextLink;
    m_links.emplace(id, std::move(link));
    return reinterpret_cast<remixapi_TextureLinkHandle>(uintptr_t(id));
#else
    (void)info;
    throw std::runtime_error("Direct3D 11 textures need Windows");
#endif
  }

  bool TextureLinks::close(remixapi_TextureLinkHandle link) {
    // (A copy on its way keeps the link until its command buffer is used again.)
    return m_links.erase(uint64_t(reinterpret_cast<uintptr_t>(link))) != 0;
  }

  std::shared_ptr<TextureLinks::Link> TextureLinks::find(remixapi_TextureLinkHandle link) const {
    const auto found = m_links.find(uint64_t(reinterpret_cast<uintptr_t>(link)));
    if (found == m_links.end())
      throw std::runtime_error("no such link");
    return found->second;
  }

  std::shared_ptr<scene::LinkedImage> TextureLinks::makeImage(const scene::LinkFormat &format, uint32_t width,
                                                              uint32_t height, uint32_t levels) {
    const auto stored = VkFormat(format.stored);
    VkFormatProperties support;
    vkGetPhysicalDeviceFormatProperties(m_queue.physical, stored, &support);
    constexpr VkFormatFeatureFlags needed =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((support.optimalTilingFeatures & needed) != needed)
      throw std::runtime_error("the card cannot sample this texture's format");
    auto out = std::make_shared<scene::LinkedImage>();
    out->owner = m_images;
    out->format = stored;
    {
      std::lock_guard lock(m_images->mutex);
      m_images->images.insert(out.get());
    }
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = stored;
    image.extent = {width, height, 1};
    image.mipLevels = levels;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    check(vkCreateImage(m_queue.device, &image, nullptr, &out->image), "the texture's image");
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(m_queue.device, out->image, &need);
    out->bytes = need.size;
    const uint32_t type = memoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const bool shared = need.size <= sharedBlockBytes / 2;
    auto block = shared ? m_block.lock() : nullptr;
    VkDeviceSize offset = 0;
    if (block) {
      offset = (block->used + need.alignment - 1) / need.alignment * need.alignment;
      if (block->type != type || offset + need.size > block->size)
        block.reset();
    }
    if (!block) {
      offset = 0;
      block = std::make_shared<LinkedMemory>();
      block->device = m_queue.device;
      block->type = type;
      block->size = shared ? sharedBlockBytes : need.size;
      VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocate.allocationSize = block->size;
      allocate.memoryTypeIndex = type;
      check(vkAllocateMemory(m_queue.device, &allocate, nullptr, &block->memory), "the texture's memory");
      if (shared)
        m_block = block;
    }
    out->memory = block;
    check(vkBindImageMemory(m_queue.device, out->image, block->memory, offset), "binding the texture's memory");
    block->used = offset + need.size;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out->image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = stored;
    // One channel shows in all three, as in textures given to CreateTexture.
    if (stored == VK_FORMAT_BC4_UNORM_BLOCK)
      view.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_ONE};
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
    check(vkCreateImageView(m_queue.device, &view, nullptr, &out->view), "the texture's view");
    return out;
  }

  TextureLinks::Submission &TextureLinks::freeSubmission() {
    Submission *free = nullptr;
    for (auto &submission : m_submissions) {
      if (submission->pending && vkGetFenceStatus(m_queue.device, submission->done) == VK_SUCCESS) {
        submission->pending = false;
        submission->link.reset();
        submission->image.reset();
      }
      if (!submission->pending && !free)
        free = submission.get();
    }
    if (free)
      return *free;
    auto made = std::make_unique<Submission>();
    VkCommandBufferAllocateInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    command.commandPool = m_pool;
    command.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(m_queue.device, &command, &made->command), "a command buffer");
    const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check(vkCreateFence(m_queue.device, &fence, nullptr, &made->done), "a fence");
    m_submissions.push_back(std::move(made));
    return *m_submissions.back();
  }

  std::shared_ptr<scene::LinkedImage> TextureLinks::create(remixapi_TextureLinkHandle handle,
                                                           const scene::LinkFormat &format,
                                                           const remixapi_LinkedTextureInfoEXT &info,
                                                           const remixapi_TextureLinkCopyEXT &copy) {
    const auto link = find(handle);
    std::vector<scene::LinkCopy> copies;
    uint64_t bytes = 0;
    if (const char *problem = scene::linkCopies(format, info.width, info.height, info.mipLevels, link->width,
                                                link->height, link->texelBytes, copy, true, copies, bytes))
      throw std::runtime_error(problem);
    auto image = makeImage(format, info.width, info.height, info.mipLevels);
    submit(link, image, copies, bytes, info.mipLevels, copy, true);
    return image;
  }

  void TextureLinks::update(remixapi_TextureLinkHandle handle, const scene::LinkFormat &format, uint32_t width,
                            uint32_t height, uint32_t levels, const std::shared_ptr<scene::LinkedImage> &image,
                            const remixapi_TextureLinkCopyEXT &copy) {
    const auto link = find(handle);
    std::vector<scene::LinkCopy> copies;
    uint64_t bytes = 0;
    if (const char *problem = scene::linkCopies(format, width, height, levels, link->width, link->height,
                                                link->texelBytes, copy, false, copies, bytes))
      throw std::runtime_error(problem);
    submit(link, image, copies, bytes, levels, copy, false);
  }

  void TextureLinks::submit(const std::shared_ptr<Link> &link, const std::shared_ptr<scene::LinkedImage> &image,
                            const std::vector<scene::LinkCopy> &copies, uint64_t bytes, uint32_t levels,
                            const remixapi_TextureLinkCopyEXT &values, bool fresh) {
    if (values.waitValue <= link->lastSignal)
      throw std::runtime_error("the fence values do not rise");
    // (Mips laid over each other can add up to more than the surface.)
    if (bytes > link->bufferBytes)
      throw std::runtime_error("the mip levels overlap on the surface");
    auto &submission = freeSubmission();
    const VkCommandBuffer command = submission.command;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command, &begin), "recording the copy");

    // The surface from the host, its content kept, and the buffer from the
    // copy before this one. The host's value is waited for at this stage.
    VkImageMemoryBarrier surface{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    surface.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    surface.oldLayout = sharedLayout;
    surface.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    surface.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    surface.dstQueueFamilyIndex = m_queue.family;
    surface.image = link->surface;
    surface.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkMemoryBarrier buffer{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    buffer.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    buffer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &buffer, 0,
                         nullptr, 1, &surface);
    std::vector<VkBufferImageCopy> from, to;
    for (const auto &c : copies) {
      VkBufferImageCopy region{};
      region.bufferOffset = c.offset;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageOffset = {int32_t(c.x), int32_t(c.y), 0};
      region.imageExtent = {c.columns, c.rows, 1};
      from.push_back(region);
      region.imageSubresource.mipLevel = c.level;
      region.imageOffset = {};
      region.imageExtent = {c.width, c.height, 1}; // tight rows of whole blocks, as written
      to.push_back(region);
    }
    vkCmdCopyImageToBuffer(command, link->surface, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, link->buffer,
                           uint32_t(from.size()), from.data());

    // The surface back to the host, and the texture, which frames sent before
    // this may still read.
    surface.dstAccessMask = 0;
    surface.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    surface.newLayout = sharedLayout;
    std::swap(surface.srcQueueFamilyIndex, surface.dstQueueFamilyIndex);
    VkImageMemoryBarrier texture{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    texture.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    texture.oldLayout = fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    texture.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    texture.srcQueueFamilyIndex = texture.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    texture.image = image->image;
    texture.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
    buffer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    const VkImageMemoryBarrier both[] = {surface, texture};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &buffer, 0,
                         nullptr, 2, both);
    vkCmdCopyBufferToImage(command, link->buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           uint32_t(to.size()), to.data());
    texture.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    texture.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    texture.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    texture.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &texture);
    check(vkEndCommandBuffer(command), "recording the copy");

    VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    timeline.waitSemaphoreValueCount = timeline.signalSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &values.waitValue;
    timeline.pSignalSemaphoreValues = &values.signalValue;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
    info.waitSemaphoreCount = info.signalSemaphoreCount = 1;
    info.pWaitSemaphores = info.pSignalSemaphores = &link->fence;
    info.pWaitDstStageMask = &stage;
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    check(vkResetFences(m_queue.device, 1, &submission.done), "resetting a fence");
    {
      // Wholly before or after a frame: the thread that renders holds this
      // from recording to submission.
      std::lock_guard lock(*m_queue.mutex);
      check(vkQueueSubmit(m_queue.queue, 1, &info, submission.done), "sending the copy");
    }
    submission.pending = true;
    submission.waitValue = values.waitValue;
    submission.link = link;
    submission.image = image;
    link->lastSignal = values.signalValue;
  }

  // linkFormat's numbers, which the scene library knows without Vulkan.
  static constexpr bool sameNumber(VkFormat vulkan, int format) { return int(vulkan) == format; }
  static_assert(sameNumber(VK_FORMAT_R8G8B8A8_UNORM, 37) && sameNumber(VK_FORMAT_B8G8R8A8_UNORM, 44) &&
                sameNumber(VK_FORMAT_R16G16B16A16_SFLOAT, REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT) &&
                sameNumber(VK_FORMAT_BC1_RGB_UNORM_BLOCK, REMIXAPI_FORMAT_BC1_RGB_UNORM) &&
                sameNumber(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, REMIXAPI_FORMAT_BC1_RGBA_UNORM_EXT) &&
                sameNumber(VK_FORMAT_BC3_UNORM_BLOCK, 137) && sameNumber(VK_FORMAT_BC4_UNORM_BLOCK, 139) &&
                sameNumber(VK_FORMAT_BC5_UNORM_BLOCK, 141) &&
                sameNumber(VK_FORMAT_BC6H_UFLOAT_BLOCK, REMIXAPI_FORMAT_BC6H_UFLOAT_EXT) &&
                sameNumber(VK_FORMAT_BC6H_SFLOAT_BLOCK, REMIXAPI_FORMAT_BC6H_SFLOAT_EXT) &&
                sameNumber(VK_FORMAT_BC7_UNORM_BLOCK, REMIXAPI_FORMAT_BC7_UNORM));

  // What the device needs for texture links, added to its extensions. An empty
  // answer: supported (the caller enables timeline semaphores), else why not.
  std::string RemixNativeRuntime::enableTextureLinks(VkPhysicalDevice device,
                                                     std::vector<const char *> &extensions) const {
#if defined(_WIN32)
    if (!m_traceSupported)
      return "the device cannot run the path tracer";
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceFeatures2 available{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &timeline};
    vkGetPhysicalDeviceFeatures2(device, &available);
    if (!timeline.timelineSemaphore)
      return "the driver has no timeline semaphores";
    const char *needed[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
    for (const char *extension : needed)
      if (!supportsDeviceExtension(device, extension))
        return std::string("the driver lacks ") + extension;
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkPhysicalDeviceExternalSemaphoreInfo fence{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &type};
    fence.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    VkExternalSemaphoreProperties support{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(device, &fence, &support);
    if (!(support.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
      return "the driver cannot open a Direct3D fence";
    for (const char *extension : needed)
      if (std::none_of(extensions.begin(), extensions.end(),
                       [&](const char *p) { return std::strcmp(p, extension) == 0; }))
        extensions.push_back(extension);
    return {};
#else
    (void)device, (void)extensions;
    return "texture links need Windows (Direct3D 11 textures)";
#endif
  }

  remixapi_ErrorCode RemixNativeRuntime::openTextureLink(const remixapi_TextureLinkInfoEXT &info,
                                                         remixapi_TextureLinkHandle &out) {
    try {
      if (!m_textureLinkUnavailable.empty())
        throw std::runtime_error(m_textureLinkUnavailable);
      if (!m_textureLinks)
        m_textureLinks = std::make_unique<TextureLinks>(
            TextureLinks::Queue{m_physicalDevice, m_device, m_queue, m_queueFamily, &m_queueMutex});
      out = m_textureLinks->open(info);
      return REMIXAPI_ERROR_CODE_SUCCESS;
    } catch (const std::runtime_error &e) {
      SDL_Log("OpenRemix texture link: %s", e.what());
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    }
  }

  remixapi_ErrorCode RemixNativeRuntime::closeTextureLink(remixapi_TextureLinkHandle link) {
    return m_textureLinks && m_textureLinks->close(link) ? REMIXAPI_ERROR_CODE_SUCCESS
                                                         : REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  remixapi_ErrorCode RemixNativeRuntime::createLinkedTexture(remixapi_TextureLinkHandle link,
                                                             const remixapi_LinkedTextureInfoEXT &info,
                                                             const remixapi_TextureLinkCopyEXT &copy,
                                                             remixapi_TextureHandle &out) {
    if (!m_textureLinks)
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    scene::LinkFormat format;
    if (!scene::linkFormat(info.format, format) || (format.block > 1 && !m_textureCompression)) {
      SDL_Log("OpenRemix texture link: textures of format %u cannot be linked", uint32_t(info.format));
      return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
    }
    try {
      m_raster.createLinkedTexture(info, format, copy.average, m_textureLinks->create(link, format, info, copy), out);
      return REMIXAPI_ERROR_CODE_SUCCESS;
    } catch (const std::runtime_error &e) {
      SDL_Log("OpenRemix texture link: %s", e.what());
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
  }

  remixapi_ErrorCode RemixNativeRuntime::updateLinkedTexture(remixapi_TextureLinkHandle link,
                                                             remixapi_TextureHandle handle,
                                                             const remixapi_TextureLinkCopyEXT &copy) {
    const auto texture = m_raster.linkedTexture(handle);
    scene::LinkFormat format;
    if (!m_textureLinks || !texture || !scene::linkFormat(remixapi_Format(texture->linkedFormat), format))
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    try {
      const auto &p = texture->pixels;
      m_textureLinks->update(link, format, p.width, p.height, p.levels(), texture->linked, copy);
      m_raster.updateLinkedTexture(*texture, copy.average);
      return REMIXAPI_ERROR_CODE_SUCCESS;
    } catch (const std::runtime_error &e) {
      SDL_Log("OpenRemix texture link: %s", e.what());
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
  }
} // namespace remix
