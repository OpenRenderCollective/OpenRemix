#pragma once
// A host's shared textures and fences, opened in Vulkan: what the raw light
// output (runtime/raw_light.h) and the texture links (runtime/texture_link.h)
// have in common. Whether the device can is RemixNativeRuntime::enableExternalImages.
#include "runtime/external_handle.h"

#include <cstdint>
#include <string>
#include <vulkan/vulkan.h>

namespace remix::external {
  // Handles are of the one type handleProblem accepts: another one needs its
  // VkExternalMemoryHandleTypeFlagBits here and in enableExternalImages.
  struct Texture {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0; // one mip, one layer, one sample
    VkImageUsageFlags usage = 0;    // beside the host's: render target and shader resource
    void *handle = nullptr;         // stays the host's
    const char *name = "";          // for the messages: "the colour texture"
  };
  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
  };

  // These throw std::runtime_error with the step that failed. What was made
  // until then is in `out`, for the caller to destroy.
  void openTexture(VkPhysicalDevice physical, VkDevice device, const Texture &texture, Image &out);
  void openFence(VkDevice device, void *handle, VkSemaphore &out); // a timeline semaphore
  void destroy(VkDevice device, Image &image);

  // The card's LUID; false where the driver has none (only Windows does).
  // Needs a Vulkan 1.1 instance.
  bool cardLuid(VkPhysicalDevice device, uint8_t *luid);
  // Textures are shared on one card only: says which two there are if `luid`
  // (all zero: not given) is another card than the renderer's, else empty.
  std::string otherCard(VkPhysicalDevice device, const uint8_t *luid);
} // namespace remix::external
