#pragma once
// Host passes (remixapi_HostPassEXT): the host's screen-space passes replayed
// on the composed frame, with its own shaders, before the UI. Targets the
// host names are images of this module (in GENERAL layout throughout); the
// frame is a raw copy of the swapchain image in its UNORM sibling format,
// copied back when a pass wrote it. Pipelines, layouts, samplers and shader
// modules go through the pipeline service (interned, compiled off the
// caller's thread). Render thread, except register/destroy/submit, which the
// API serializes with it through its lock. Metal builds share the API side
// (validation, submission, uploads) and replay the passes in
// metal/host_passes.mm.
#include "platform/gpu_frames.h"
#include <remix/remix_native_ext.h>
#include <cstdint>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#if !defined(REMIX_METAL)
#include <vulkan/vulkan.h>
#endif

namespace remix {
  class HostPasses {
  public:
#if defined(REMIX_METAL)
    void initialize(void *device); // an id<MTLDevice>
#else
    void initialize(VkPhysicalDevice physical, VkDevice device);
#endif
    void destroy(); // after the device is idle
    remixapi_ErrorCode registerShader(const remixapi_HostShaderInfoEXT &info, remixapi_HostShaderHandleEXT &out);
    remixapi_ErrorCode destroyShader(remixapi_HostShaderHandleEXT shader);
    remixapi_ErrorCode submit(const remixapi_HostPassListEXT &list);
    // For remixapi_PrepareHostPassesEXT; preparePipelines does the work.
    remixapi_ErrorCode prepare(const remixapi_HostPassListEXT *list, remixapi_Bool &ready);
    // `depth` above 1: a volume, sampled only.
    remixapi_ErrorCode updateTarget(remixapi_HostTargetHandleEXT target, uint32_t width, uint32_t height,
                                    uint32_t format, const void *pixels, uint64_t bytes, uint32_t depth = 1);
    bool pending() const;
    // The user's setting (rtx.native.hostPasses), from the frame's settings:
    // off, submissions keep only their REMIXAPI_HOST_PASS_ALWAYS_EXT passes
    // (what is pending keeps them likewise); uploads are kept for those.
    void setEnabled(bool enabled);
    // For remixapi_GetHostPassesEnabledEXT: the setting; the host asking is what
    // shows the setting in the UI (asked()).
    bool enabled() {
      m_asked = true;
      return m_enabled;
    }
    bool asked() const { return m_asked; }
    // The user's setting (rtx.native.hostPassEdges): the boundaries of what
    // the host's depth-tested draws changed on the frame are anti-aliased
    // (Vulkan only).
    void setEdgeSmoothing(bool enabled) { m_edgeSmoothing = enabled; }
    // Executes the submitted passes between the frame's render passes: the
    // swapchain `image` is in `layout` before and after. `view`: the frame's
    // REMIXAPI_HOST_TARGET_VIEW_*_EXT images (GENERAL layout); passes sampling
    // one it lacks are skipped.
#if defined(REMIX_METAL)
    // Metal: `command` an id<MTLCommandBuffer>, `frame` the frame's texture
    // (an id<MTLTexture>, read and written), `viewDepth` an id<MTLTexture> or null.
    void record(void *command, uint32_t slot, void *frame, void *viewDepth);
#else
    struct ViewImages {
      VkImageView depth = VK_NULL_HANDLE, opaqueDepth = VK_NULL_HANDLE, transmittance = VK_NULL_HANDLE;
    };
    // `sceneDepthTerms`: the two floats (a, b) of `sceneDepth`'s projection,
    // view depth = b / (d - a), for the passes that ask for them
    // (REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT); null on a frame without.
    // Twice a frame: first without `hud`, then the REMIXAPI_HOST_PASS_HUD_EXT
    // passes, which end the frame's list.
    void record(VkCommandBuffer command, uint32_t slot, VkImage image, VkFormat format, VkExtent2D extent,
                VkImageLayout imageLayout, const ViewImages &view, VkDescriptorImageInfo sceneDepth,
                const float *sceneDepthTerms, bool hud);
    // Every frame, with its format: requests the pipelines of the prepared
    // draws until all are compiled.
    void preparePipelines(VkFormat format);
    // The passes on REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT, which run within
    // the tracer's frame. beginPaint, before the tracer prepares its frame:
    // the paint image at its render extent (GENERAL layout, sampled in the
    // frame's command buffer only after recordPaint), or null when no pending
    // pass paints. recordPaint, once the opaque surfaces' depth is known:
    // clears the image and draws them; false: nothing drew (their pipelines
    // are compiling). record then runs the rest of the same list.
    VkImageView beginPaint(VkCommandBuffer command, uint32_t slot, VkExtent2D extent);
    bool recordPaint(VkCommandBuffer command, VkImageView opaqueDepth, const float jitter[2]);
    // A pending pass samples REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT: the frame
    // captures the scene's depth for record's `sceneDepth` (its view and layout).
    bool wantsSceneDepth();
#endif
    remixapi_HostPassStatisticsEXT statistics() const;

  private:
    // The target formats a host uploads (VkFormat values, as the API takes them).
    static constexpr uint32_t formatRgba8 = 37, formatBgra8 = 44; // VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM
    static constexpr uint32_t formatRgba16f = 97;                 // VK_FORMAT_R16G16B16A16_SFLOAT
    struct Shader {
      bool vertex = false; // else a fragment shader
      std::vector<remixapi_HostShaderBindingEXT> bindings;
      uint32_t pushBytes = 0;
      std::vector<uint32_t> code; // kept: the module is interned by its code
#if defined(REMIX_METAL)
      // metal/host_passes.mm: the translated function (a retained id<MTLFunction>) and the Metal
      // slot of each binding (buffers from bufferBase, textures and samplers from 0).
      std::shared_ptr<void> function;
      std::map<uint32_t, uint32_t> slots;
#else
      VkShaderModule module = VK_NULL_HANDLE;
      VkShaderStageFlagBits stage{};
#endif
    };
    // The shader's GPU form (module or translation); false when it cannot have one.
    bool createModule(Shader &shader);
    // A submitted pass with its data copied.
    struct Pass {
      remixapi_HostPassEXT info{};
      std::vector<remixapi_HostPassBufferEXT> buffers;
      std::vector<remixapi_HostPassSamplerEXT> samplers;
      std::vector<remixapi_HostPassVertexBindingEXT> vertexBindings;
      std::vector<remixapi_HostPassAttributeEXT> attributes;
      std::vector<uint8_t> data; // buffers', push constants' and vertices' bytes, in that order
      std::vector<uint32_t> indices;
      bool always = false; // REMIXAPI_HOST_PASS_ALWAYS_EXT: replayed while the setting is off
      // REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT: record writes the frame's
      // scene depth terms over the last 8 bytes of its push constants.
      bool sceneDepthTerms = false;
      // REMIXAPI_HOST_PASS_SRGB_WRITE_EXT: drawn through the target's sRGB views.
      bool srgbWrite = false;
      bool hud = false; // REMIXAPI_HOST_PASS_HUD_EXT
      // A pass of the runtime's own, added in record around a run of the
      // host's depth-tested draws on the frame (edge smoothing): kEdge*.
      uint8_t edge = 0;
    };
    // Checks a host's pass and copies it with its data (m_mutex held).
    remixapi_ErrorCode copyPass(const remixapi_HostPassEXT &info, uint32_t flags, Pass &pass) const;
    // A target's contents from the host, uploaded before the frame's passes.
    struct Upload {
      remixapi_HostTargetHandleEXT target;
      uint32_t format; // formatRgba8, formatBgra8 or formatRgba16f
      uint32_t width, height, depth;
      std::vector<uint8_t> pixels;
    };
#if defined(REMIX_METAL)
    struct Metal; // metal/host_passes.mm
    std::shared_ptr<Metal> m_metal;
#else
    struct Target {
      VkImage image = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkImageView view = VK_NULL_HANDLE;    // identity: the attachment
      VkImageView sampled = VK_NULL_HANDLE; // swizzled as `channels` says: what passes sample
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      VkRenderPass pass = VK_NULL_HANDLE;
      // The frame only: with the frame depth attached (draws that test depth).
      VkRenderPass depthPass = VK_NULL_HANDLE;
      VkFramebuffer depthFramebuffer = VK_NULL_HANDLE;
      // An 8-bit target's sRGB sibling format (UNDEFINED: it has none) and the
      // same views, passes and framebuffers in it: what a pass with
      // REMIXAPI_HOST_PASS_SRGB_WRITE_EXT draws through and a sampler with
      // REMIXAPI_HOST_SAMPLER_SRGB_EXT reads.
      VkFormat srgbFormat = VK_FORMAT_UNDEFINED;
      VkImageView srgbView = VK_NULL_HANDLE, srgbSampled = VK_NULL_HANDLE;
      VkRenderPass srgbPass = VK_NULL_HANDLE, srgbDepthPass = VK_NULL_HANDLE;
      VkFramebuffer srgbFramebuffer = VK_NULL_HANDLE, srgbDepthFramebuffer = VK_NULL_HANDLE;
      VkFormat format{};
      VkExtent2D extent{};
      uint32_t channels = 0;    // REMIXAPI_HOST_CHANNELS_*
      uint32_t depth = 1;       // above 1: a 3D image, sampled only (no render pass)
      bool initialized = false; // in GENERAL layout
      uint64_t lastFrame = 0;
    };
    struct Layout {
      VkDescriptorSetLayout set = VK_NULL_HANDLE;
      VkPipelineLayout pipeline = VK_NULL_HANDLE;
      std::vector<remixapi_HostShaderBindingEXT> bindings;
      uint32_t pushBytes = 0;
    };
    struct Slot {
      VkBuffer buffer = VK_NULL_HANDLE; // host-visible: uniform, vertex and index data of the frame's passes
      VkDeviceMemory memory = VK_NULL_HANDLE;
      uint8_t *mapped = nullptr;
      VkDeviceSize size = 0, used = 0;
      VkDescriptorPool pool = VK_NULL_HANDLE;
    };
    Target &target(remixapi_HostTargetHandleEXT handle, VkFormat format, VkExtent2D extent, uint32_t channels,
                   uint32_t depth = 1);
    // REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT: a depth image of the frame's size with its depth-only pass.
    Target &frameDepth(VkCommandBuffer command, VkExtent2D extent);
    // The frame's pass and framebuffer with that depth attached.
    void attachDepth(Target &frame, const Target &depth);
    void destroyTarget(Target &target);
    // A target replaced (resized, reformatted) while frames in flight may
    // still sample or write it: destroyed once they have finished.
    void retireTarget(Target &target);
    // A render pass that loads and keeps its attachments, GENERAL throughout
    // (interned: the same formats give the same pass). `depth` UNDEFINED: none.
    VkRenderPass renderPass(VkFormat color, VkFormat depth);
    // The shaders of a host's draw; null once the host destroyed one.
    std::pair<std::shared_ptr<Shader>, std::shared_ptr<Shader>> shaders(const Pass &pass) const;
    const Layout &layout(const Shader &vertex, const Shader &fragment);
    VkPipeline pipeline(const Pass &pass, const Shader &vertex, const Shader &fragment, const Layout &layout,
                        VkRenderPass renderPass, bool depthOnly);
    // The list a frame replays, taken once: its passes, after the uploads are
    // recorded and the slot's staging and descriptors made ready for them.
    struct Frame {
      uint32_t slot = 0;
      std::vector<Pass> passes; // without the following
      std::vector<Pass> hud;    // REMIXAPI_HOST_PASS_HUD_EXT
      std::vector<Pass> paint;  // on REMIXAPI_HOST_TARGET_SURFACE_PAINT_EXT
    };
    Frame begin(VkCommandBuffer command, uint32_t slot);
    // What a run of passes draws on and samples.
    struct Replay {
      Target *frame = nullptr; // the frame's copy; null while painting
      VkFormat frameFormat = VK_FORMAT_UNDEFINED;
      VkExtent2D extent{};
      ViewImages view;
      VkDescriptorImageInfo sceneDepth{};
      const float *sceneDepthTerms = nullptr;
      const float *jitter = nullptr; // painting: the tracer's, in pixels
    };
    struct Replayed {
      bool frameWritten = false;
      uint32_t draws = 0;
    };
    Replayed replay(VkCommandBuffer command, Slot &slot, const std::vector<Pass> &passes, const Replay &target);
    // Edge smoothing: the runtime's passes around each run of the host's
    // depth-tested draws on the frame (a copy of the frame before, then the
    // mask of what changed, the smoothed frame and its copy back).
    void addEdgePasses(std::vector<Pass> &passes, VkExtent2D extent);
    VkDeviceSize stage(Slot &slot, const void *data, VkDeviceSize bytes, VkDeviceSize alignment);
    void reserve(Slot &slot, VkDeviceSize bytes);
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const;
    void barrier(VkCommandBuffer command, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags source,
                 VkAccessFlags destination, VkPipelineStageFlags sourceStage, VkPipelineStageFlags destinationStage);
    void blit(VkCommandBuffer command, VkImage source, VkExtent2D sourceExtent, const int32_t sourceRect[4],
              VkImage destination, VkExtent2D destinationExtent, const int32_t targetRect[4], bool linear);

    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties m_memory{};
    std::map<remixapi_HostTargetHandleEXT, Target> m_targets; // 0: the frame's copy
    std::map<std::pair<remixapi_HostShaderHandleEXT, remixapi_HostShaderHandleEXT>, Layout> m_layouts;
    std::map<std::string, VkPipeline> m_pipelines;
    Slot m_slots[gpuFrameCount];
    std::vector<std::pair<uint64_t, Target>> m_retired; // the frame each was replaced in
    std::optional<Frame> m_begun;                       // by beginPaint or record, until the HUD's record
    // Edge smoothing's stages (the upscaler's fullscreen triangle, the mask
    // and the resolve), made on first use; m_edgeFailed if they could not be.
    std::shared_ptr<Shader> m_edgeVertex, m_edgeMask, m_edgeResolve;
    bool m_edgeFailed = false;
#endif
    bool ready() const; // initialized, until destroy()
    uint64_t m_nextShader = 1;
    std::map<remixapi_HostShaderHandleEXT, std::shared_ptr<Shader>>
        m_shaders; // a shader outlives its handle while a frame uses it
    std::vector<Pass> m_pending;
    // m_pending was replayed at least once (record). False: the next
    // submission keeps its passes into host targets (REMIXAPI_HOST_PASS_KEPT_EXT).
    bool m_pendingRecorded = true;
    std::vector<Upload> m_uploads;
    // The draws of prepare(), and whether each has its pipeline for a frame of
    // m_preparedFormat (a VkFormat).
    std::vector<Pass> m_prepared;
    bool m_preparedReady = true;
    uint32_t m_preparedFormat = 0;
    uint64_t m_frame = 0;
    std::atomic<bool> m_enabled{false}, m_asked{false}, m_edgeSmoothing{true};
    mutable std::mutex m_mutex; // m_pending, m_prepared, m_uploads, m_shaders, m_stats (API thread vs render thread)
    remixapi_HostPassStatisticsEXT m_stats{.structSize = sizeof(remixapi_HostPassStatisticsEXT)};
  };
} // namespace remix
