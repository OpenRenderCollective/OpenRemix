#pragma once
#include "raster/linked_image.h"
#include "scene/linked_texture.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <vulkan/vulkan.h>

// Textures copied on the card from a Direct3D 11 host's shared surface
// (remix_texture_link_ext.h, docs/features/texture-link.md).
namespace remix {
  // Every linked image alive, so that the device can take them with it while
  // a texture still names one.
  struct LinkedImages {
    std::mutex mutex;
    VkDevice device = VK_NULL_HANDLE;
    std::unordered_set<scene::LinkedImage *> images;
    void close();
  };

  class TextureLinks {
  public:
    struct Queue {
      VkPhysicalDevice physical;
      VkDevice device;
      VkQueue queue;
      uint32_t family;
      std::recursive_mutex *mutex; // guards every submission to `queue`
    };
    explicit TextureLinks(const Queue &queue);
    ~TextureLinks(); // the device is idle

    // These throw std::runtime_error with the reason.
    remixapi_TextureLinkHandle open(const remixapi_TextureLinkInfoEXT &info);
    bool close(remixapi_TextureLinkHandle link);
    std::shared_ptr<scene::LinkedImage> create(remixapi_TextureLinkHandle link, const scene::LinkFormat &format,
                                               const remixapi_LinkedTextureInfoEXT &info,
                                               const remixapi_TextureLinkCopyEXT &copy);
    void update(remixapi_TextureLinkHandle link, const scene::LinkFormat &format, uint32_t width, uint32_t height,
                uint32_t levels, const std::shared_ptr<scene::LinkedImage> &image,
                const remixapi_TextureLinkCopyEXT &copy);
    // Before the device is waited for: a copy whose host never signalled is
    // let go, or that wait would not end.
    void finish();

  private:
    struct Link;
    struct Submission {
      VkCommandBuffer command = VK_NULL_HANDLE;
      VkFence done = VK_NULL_HANDLE;
      bool pending = false;
      uint64_t waitValue = 0;
      std::shared_ptr<Link> link;
      std::shared_ptr<scene::LinkedImage> image;
    };
    std::shared_ptr<Link> find(remixapi_TextureLinkHandle link) const;
    std::shared_ptr<scene::LinkedImage> makeImage(const scene::LinkFormat &format, uint32_t width, uint32_t height,
                                                  uint32_t levels);
    void submit(const std::shared_ptr<Link> &link, const std::shared_ptr<scene::LinkedImage> &image,
                const std::vector<scene::LinkCopy> &copies, uint64_t bytes, uint32_t levels,
                const remixapi_TextureLinkCopyEXT &values, bool fresh);
    Submission &freeSubmission();
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const;

    Queue m_queue;
    VkPhysicalDeviceMemoryProperties m_memory{};
    VkCommandPool m_pool = VK_NULL_HANDLE;
    std::shared_ptr<LinkedImages> m_images;
    std::weak_ptr<LinkedMemory> m_block; // the shared block being filled
    std::unordered_map<uint64_t, std::shared_ptr<Link>> m_links;
    [[maybe_unused]] uint64_t m_nextLink = 0; // (only Windows opens any)
    std::vector<std::unique_ptr<Submission>> m_submissions;
  };
} // namespace remix
