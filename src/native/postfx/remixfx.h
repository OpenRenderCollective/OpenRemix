#pragma once
#include "postfx/remixfx_frame.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan.h>

namespace remix::postfx {
  // Runs RemixFX effects: single compute shader files written for Remix Plus,
  // unchanged. A folder holds each effect's source, whose header names its
  // passes, textures and settings, and its compiled shaders beside it. Only
  // the compiled shaders run; nothing is compiled from source here.
  //
  // An effect that cannot run is skipped with one line in the log and the
  // reason in status(); the picture goes on without it. One that is switched
  // off costs nothing on the graphics card and keeps only the textures its
  // header marks 'persist' and those from files.
  struct RemixFxSettings {
    bool enabled = true;
    // Absolute. Searched with its subfolders; the effects run in path order.
    std::filesystem::path folder;
    std::string states; // "effect=1;effect=0"
    std::string values; // "effect/parameter=1 2 3;..."
  };

  // What the traced frame offers the effects. Without one they still run,
  // with no scene inputs flagged and an identity camera.
  struct RemixFxScene {
    bool valid = false;
    remixfx::Camera camera;
    // GENERAL layout, camera.renderSize: the distance along the view, and the
    // motion to the previous frame in render pixels.
    VkImageView depth = VK_NULL_HANDLE, motion = VK_NULL_HANDLE;
    float depthMiss = 0;     // the depth image's value where no surface is
    float metersToWorld = 1; // world units in a metre
    float exposure = 1;      // the picture's scale before tone mapping
    bool cameraCut = false;
  };

  // The picture the effects change in place.
  struct RemixFxTarget {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE; // Hdr only
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    VkExtent2D extent{};
  };

  // For the menu.
  struct RemixFxStatus {
    std::string id, name;
    bool display = false; // else in the linear frame, before tone mapping
    bool enabled = false;
    bool failed = false;
    std::string message;    // why it does not run, or empty
    float milliseconds = 0; // on the graphics card, while it runs and where it can be measured
  };

  class RemixFx {
  public:
    using Log = std::function<void(const std::string &)>;
    // Where in the frame: Hdr is the linear frame after upscaling and before
    // exposure, bloom and tone mapping; Display the finished one before the HUD.
    enum class Stage { Hdr, Display };

    RemixFx();
    ~RemixFx();
    RemixFx(const RemixFx &) = delete;
    RemixFx &operator=(const RemixFx &) = delete;

    // apiVersion: what the device was created for. The device has unformatted
    // storage image access enabled wherever it is supported.
    void initialize(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily, uint32_t apiVersion, Log log);
    // With the device idle, before it is destroyed. initialize() may follow.
    void destroy();

    // Any thread. Cheap when nothing changed.
    void configure(const RemixFxSettings &settings);
    // Any thread: remixapi_SetGameValue. An effect's setting that names this
    // key in its header follows it from the next frame.
    void setGameValue(const std::string &key, const std::string &value);
    std::vector<RemixFxStatus> status() const;
    // The folder's state in a sentence, or empty while effects are loaded.
    std::string folderStatus() const;

    // The recording thread, outside a render pass: once a frame before the
    // other two, when the slot's previous frame has finished.
    void beginFrame(VkCommandBuffer command, uint32_t slot);
    // Whether record() has work at that place in this frame.
    bool pending(Stage stage) const;
    // Runs the stage's effects over the target, which is left in its layout
    // and as it was if none of them could run.
    //   Hdr: RGBA16F or RGBA32F in GENERAL with storage and sampled usage. Its
    //   alpha is kept.
    //   Display: an 8-bit RGBA or BGRA image, or an RGBA16F one, with gamma 2.2
    //   values and transfer usage. The effects see it linear.
    void record(VkCommandBuffer command, Stage stage, const RemixFxTarget &target, const RemixFxScene &scene);

  private:
    struct Gpu;
    std::unique_ptr<Gpu> m_gpu;
    // Kept while there is no device: a host may set values before it.
    std::mutex m_gameMutex;
    std::unordered_map<std::string, std::string> m_gameValues;
    std::vector<std::string> m_newGameValues; // keys not looked for in the effects yet
  };
} // namespace remix::postfx
