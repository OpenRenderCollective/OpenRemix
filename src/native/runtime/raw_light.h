#pragma once
// The raw light output (remix_raw_light_ext.h, docs/features/raw-light.md):
// a Direct3D 11 host's textures and fence opened in Vulkan, and the pass that
// draws the frame's linear light and depth into them.
#include "runtime/external_image.h"
#include "runtime/raw_light_depth.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace remix::raw {
  // One Present's part of the fence, and the depth it wants.
  struct Frame {
    uint64_t wait = 0, signal = 0;
    DepthTarget depth;
  };
  // The frame before exposure, bloom and tone mapping (PathTracer::linearFrame).
  // Images in GENERAL; `depth` null: the colour's alpha.
  struct Source {
    VkImageView color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
    DepthTerms terms; // of that depth
    bool haveTerms = false;
  };

  class Output {
  public:
    Output(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily, uint32_t slots);
    ~Output(); // nothing on the queue may still use it
    Output(const Output &) = delete;
    Output &operator=(const Output &) = delete;

    // Opens the host's textures and fence. Throws std::runtime_error with the
    // step that failed.
    void open(const remixapi_RawLightOutputEXT &output);
    // Outside a render pass: takes both textures from the host, draws and
    // hands them back. The submission waits for the host's value at
    // waitStage and signals the frame's.
    void record(VkCommandBuffer command, uint32_t slot, const Source &source, const DepthTarget &depth);
    static constexpr VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

    VkSemaphore fence() const { return m_fence; }
    VkExtent2D extent() const { return m_extent; }
    float colorScale() const { return m_colorScale; }
    const DepthTarget &depth() const { return m_depth; }

    uint64_t acceptedSignal = 0; // the last SetRawLightFrameEXT's (caller's thread)

  private:
    struct Image : external::Image {
      VkImageView view = VK_NULL_HANDLE;
    };
    void openImage(Image &out, VkFormat format, void *handle, const char *name);
    void createPass();
    void destroy();

    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    uint32_t m_family = 0, m_slots = 0;
    VkExtent2D m_extent{};
    float m_colorScale = 1;
    DepthTarget m_depth;
    Image m_images[2]; // colour, depth
    uint32_t m_count = 0;
    VkSemaphore m_fence = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> m_sets;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkRenderPass m_pass = VK_NULL_HANDLE;
    VkFramebuffer m_framebuffer = VK_NULL_HANDLE;
    VkPipeline m_pipeline = VK_NULL_HANDLE;
  };

  // What GetRawLightStatusEXT reports: written by the thread that submits,
  // read under the API mutex.
  struct Status {
    std::mutex mutex;
    uint64_t submitted = 0, written = 0;
    float exposure = 1;
    std::string message;
  };
} // namespace remix::raw
