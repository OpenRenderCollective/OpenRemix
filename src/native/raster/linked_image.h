#pragma once
#include <memory>
#include <vulkan/vulkan.h>

namespace remix {
  struct LinkedImages;
  struct LinkedMemory;
  namespace scene {
    // The image of a linked texture (Texture::linked): made by the runtime
    // (runtime/texture_link.cpp), sampled by the renderer, always in
    // SHADER_READ_ONLY_OPTIMAL between submissions. Whoever still needs it
    // (the scene, frames in flight, copies on their way) holds a reference.
    struct LinkedImage {
      std::shared_ptr<LinkedImages> owner;
      VkImage image = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkDeviceSize bytes = 0;
      // A block several images share, or memory of its own.
      std::shared_ptr<LinkedMemory> memory;
      ~LinkedImage();
    };
  } // namespace scene
} // namespace remix
