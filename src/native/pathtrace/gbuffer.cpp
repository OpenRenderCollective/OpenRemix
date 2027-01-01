#include "pathtrace/gpu.h"
#include "pathtrace/shader_code.h"
#include "platform/frame_commands.h"
#include "runtime/pipelines.h"

namespace remix {
  using namespace trace::detail;
  namespace {
    // Pass 0's colour attachments: every primary image but the stable depth
    // (primary[4], pass 1's), in order.
    constexpr unsigned primaryColors = 7;
  } // namespace

  void PathTracer::Gpu::destroyPrimary() {
    for (unsigned i = 0; i < 2; ++i) {
      if (primaryPipeline[i])
        pipeline::destroyPipeline(device, primaryPipeline[i], nullptr);
      if (primaryFramebuffer[i])
        vkDestroyFramebuffer(device, primaryFramebuffer[i], nullptr);
      if (primaryPass[i])
        pipeline::destroyRenderPass(device, primaryPass[i], nullptr);
      primaryPipeline[i] = VK_NULL_HANDLE;
      primaryFramebuffer[i] = VK_NULL_HANDLE;
      primaryPass[i] = VK_NULL_HANDLE;
    }
    for (unsigned i = 2; i < 6; ++i)
      if (primaryPipeline[i]) {
        pipeline::destroyPipeline(device, primaryPipeline[i], nullptr);
        primaryPipeline[i] = VK_NULL_HANDLE;
      }
    if (primaryLayout)
      pipeline::destroyPipelineLayout(device, primaryLayout, nullptr);
    primaryLayout = VK_NULL_HANDLE;
    for (auto &target : primary)
      target.reset();
    if (geometryFramebuffer)
      vkDestroyFramebuffer(device, geometryFramebuffer, nullptr);
    geometryFramebuffer = VK_NULL_HANDLE;
    for (auto &target : geometry)
      target.reset();
    primaryInitialized = false;
  }

  void PathTracer::Gpu::createPrimary(VkFormat depthFormat, VkImageView depthView) {
    // Position and previous position retain float32 precision. Normal/flags and
    // linear albedo use smaller attachments to limit G-buffer bandwidth.
    // The relief record (SCCR displacement, relief.glsl reliefPack) is
    // integer: the displaced UV's float bits, triangle, surface, depth offset.
    const VkFormat formats[] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32G32B32A32_SFLOAT,
                                VK_FORMAT_R32_SFLOAT,          VK_FORMAT_R16G16B16A16_SFLOAT,
                                VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_UINT};
    for (unsigned i = 0; i < 8; ++i)
      primary[i] = image(true, formats[i], i == 4 ? displayExtent : extent);
    viewEffects = image(true, VK_FORMAT_R16G16B16A16_UINT, extent);
    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PrimaryPush)};
    VkPipelineLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                  .setLayoutCount = 1,
                                  .pSetLayouts = &setLayout,
                                  .pushConstantRangeCount = 1,
                                  .pPushConstantRanges = &push};
    check(pipeline::createPipelineLayout(device, &li, nullptr, &primaryLayout));

    for (unsigned pass = 0; pass < 2; ++pass) {
      if (!preparedRasterPrimary && (!pass || !upscaler))
        continue;
      const VkExtent2D size = pass ? displayExtent : extent;
      const unsigned colors = pass ? 1 : primaryColors;
      VkAttachmentDescription attachments[primaryColors + 1] = {};
      VkAttachmentReference references[primaryColors] = {};
      VkImageView views[primaryColors + 1] = {};
      for (unsigned i = 0; i < colors; ++i) {
        const unsigned target = pass ? 4 : i >= 4 ? i + 1 : i;
        attachments[i] = {.format = formats[target],
                          .samples = VK_SAMPLE_COUNT_1_BIT,
                          .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                          .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                          .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                          .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
        references[i] = {i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        views[i] = primary[target]->view;
      }
      attachments[colors] = {.format = depthFormat,
                             .samples = VK_SAMPLE_COUNT_1_BIT,
                             .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                             .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                             .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                             .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                             .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      views[colors] = depthView;
      VkAttachmentReference depth{colors, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                   .colorAttachmentCount = colors,
                                   .pColorAttachments = references,
                                   .pDepthStencilAttachment = &depth};
      const auto attachmentStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      VkSubpassDependency dependencies[] = {
          {.srcSubpass = VK_SUBPASS_EXTERNAL,
           .dstSubpass = 0,
           .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
           .dstStageMask = attachmentStages,
           .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
           .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT},
          {.srcSubpass = 0,
           .dstSubpass = VK_SUBPASS_EXTERNAL,
           .srcStageMask = attachmentStages,
           .dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | attachmentStages,
           .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
           .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT}};
      VkRenderPassCreateInfo rp{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                .attachmentCount = colors + 1,
                                .pAttachments = attachments,
                                .subpassCount = 1,
                                .pSubpasses = &subpass,
                                .dependencyCount = 2,
                                .pDependencies = dependencies};
      check(pipeline::createRenderPass(device, &rp, nullptr, &primaryPass[pass]));
      VkFramebufferCreateInfo fb{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                 .renderPass = primaryPass[pass],
                                 .attachmentCount = colors + 1,
                                 .pAttachments = views,
                                 .width = size.width,
                                 .height = size.height,
                                 .layers = 1};
      check(vkCreateFramebuffer(device, &fb, nullptr, &primaryFramebuffer[pass]));
      if (!pass && geometryExtent.width) {
        // The same attachments at the geometry's size (TraceOptions::lightingScale).
        for (unsigned i = 0; i < primaryColors; ++i) {
          geometry[i] = image(true, formats[i >= 4 ? i + 1 : i], geometryExtent);
          views[i] = geometry[i]->view;
        }
        fb.width = geometryExtent.width;
        fb.height = geometryExtent.height;
        check(vkCreateFramebuffer(device, &fb, nullptr, &geometryFramebuffer));
        geometryPick = true;
        for (unsigned i = 0; i < primaryColors; ++i) {
          VkFormatProperties properties{};
          vkGetPhysicalDeviceFormatProperties(physical, formats[i >= 4 ? i + 1 : i], &properties);
          constexpr VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
          geometryPick &= (properties.optimalTilingFeatures & blit) == blit;
        }
      }

      try {
        createPrimaryPipelines(pass, reliefSettingsOff, primaryPipeline);
        primaryReliefOut = reliefSettingsOff;
      } catch (VkResult result) {
        // Displacement was switched moments ago and its pipelines still
        // compile: the earlier ones, until updatePrimaryPipelines has them.
        if (result != VK_NOT_READY || pass || primaryReliefOut == reliefSettingsOff)
          throw;
        createPrimaryPipelines(pass, primaryReliefOut, primaryPipeline);
      }
    }
  }

  // The pipelines of one pass of the G-buffer (gpu.h primaryPipeline); pass
  // 0's shading ones without the displacement parts in reliefOut.
  void PathTracer::Gpu::createPrimaryPipelines(unsigned pass, uint32_t reliefOut, VkPipeline (&pipelines)[6]) {
    const unsigned colors = pass ? 1 : primaryColors;
    // The fragment stages that shade: relief.glsl's constants.
    const VkBool32 relief[] = {VkBool32(!(reliefOut & variantNoDisplacement)),
                               VkBool32(!(reliefOut & variantNoReliefSoft)),
                               VkBool32(!(reliefOut & variantNoReliefWalls))};
    const VkSpecializationMapEntry entries[] = {{19, 0, sizeof(VkBool32)},
                                                {20, sizeof(VkBool32), sizeof(VkBool32)},
                                                {21, 2 * sizeof(VkBool32), sizeof(VkBool32)}};
    const VkSpecializationInfo specialization{uint32_t(std::size(entries)), entries, sizeof(relief), relief};
    VkShaderModule modules[2] = {};
    const trace::ShaderCode code[] = {trace::shader(trace::Stage::gbufferVert),
                                      trace::shader(pass ? trace::Stage::depthFrag : trace::Stage::gbufferFrag)};
    try {
      VkPipelineShaderStageCreateInfo stages[2] = {};
      for (unsigned i = 0; i < 2; ++i) {
        VkShaderModuleCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code[i].bytes, .pCode = code[i].code};
        check(pipeline::createShaderModule(device, &info, nullptr, &modules[i]));
        stages[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                     .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                     .module = modules[i],
                     .pName = "main",
                     .pSpecializationInfo = i && !pass ? &specialization : nullptr};
      }
      VkPipelineVertexInputStateCreateInfo vertex{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo assembly{.sType =
                                                          VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
          .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      VkPipelineViewportStateCreateInfo viewport{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
      VkPipelineRasterizationStateCreateInfo raster{.sType =
                                                        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
          .polygonMode = VK_POLYGON_MODE_FILL,
          .cullMode = VK_CULL_MODE_NONE,
          .frontFace = VK_FRONT_FACE_CLOCKWISE,
          .lineWidth = 1};
      VkPipelineMultisampleStateCreateInfo samples{.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
          .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      VkPipelineDepthStencilStateCreateInfo depthState{.sType =
                                                           VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
          .depthTestEnable = VK_TRUE,
          .depthWriteEnable = VK_TRUE,
          .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
          .maxDepthBounds = 1};
      VkPipelineColorBlendAttachmentState blend[primaryColors] = {};
      for (unsigned i = 0; i < colors; ++i)
        blend[i].colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo blending{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
          .attachmentCount = colors,
          .pAttachments = blend};
      VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = 2,
                                               .pDynamicStates = states};
      VkGraphicsPipelineCreateInfo pipeline{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                            .stageCount = 2,
                                            .pStages = stages,
                                            .pVertexInputState = &vertex,
                                            .pInputAssemblyState = &assembly,
                                            .pViewportState = &viewport,
                                            .pRasterizationState = &raster,
                                            .pMultisampleState = &samples,
                                            .pDepthStencilState = &depthState,
                                            .pColorBlendState = &blending,
                                            .pDynamicState = &dynamic,
                                            .layout = primaryLayout,
                                            .renderPass = primaryPass[pass]};
      check(pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipelines[pass]));
      if (!pass) {
        // The G-buffer with depth tested before shading (recordPrimary):
        // surfaces that discard nowhere; then, for those that may, their
        // depth alone and their shading where that depth is theirs.
        auto variant = [&](trace::Stage stage, unsigned index) {
          const trace::ShaderCode fragment = trace::shader(stage);
          VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = fragment.bytes,
                                        .pCode = fragment.code};
          VkShaderModule module = VK_NULL_HANDLE;
          check(pipeline::createShaderModule(device, &info, nullptr, &module));
          stages[1].module = module;
          const auto result =
              pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipelines[index]);
          pipeline::destroyShaderModule(device, module, nullptr);
          stages[1].module = modules[1];
          check(result);
        };
        variant(trace::Stage::solidFrag, 3);
        depthState.depthWriteEnable = VK_FALSE;
        depthState.depthCompareOp = VK_COMPARE_OP_EQUAL;
        variant(trace::Stage::testedFrag, 5);
        depthState.depthWriteEnable = VK_TRUE;
        depthState.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        for (auto &attachment : blend)
          attachment.colorWriteMask = 0;
        stages[1].pSpecializationInfo = nullptr; // (depth alone)
        variant(trace::Stage::prepassFrag, 4);
        // Backdrop portals: the same pipeline with their fragment shader,
        // writing depth only.
        const trace::ShaderCode portal = trace::shader(trace::Stage::portalFrag);
        VkShaderModuleCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = portal.bytes, .pCode = portal.code};
        VkShaderModule module = VK_NULL_HANDLE;
        check(pipeline::createShaderModule(device, &info, nullptr, &module));
        stages[1].module = module;
        const auto result =
            pipeline::createGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipelines[2]);
        pipeline::destroyShaderModule(device, module, nullptr);
        check(result);
      }
    } catch (...) {
      for (auto module : modules)
        if (module)
          pipeline::destroyShaderModule(device, module, nullptr);
      throw;
    }
    for (auto module : modules)
      pipeline::destroyShaderModule(device, module, nullptr);
  }

  // After displacement, or a part of it, was turned on or off: the pipelines
  // compile on the workers, and the present ones draw until all are there.
  void PathTracer::Gpu::updatePrimaryPipelines() {
    if (!preparedRasterPrimary || !primaryPass[0] || primaryReliefOut == reliefSettingsOff || sequence < primaryRetryAt)
      return;
    primaryRetryAt = sequence + LightingPipeline::retryFrames;
    VkPipeline next[6] = {};
    try {
      createPrimaryPipelines(0, reliefSettingsOff, next);
    } catch (VkResult result) {
      if (result == VK_NOT_READY)
        return;
      if (result == VK_ERROR_DEVICE_LOST)
        throw;
      std::fprintf(stderr, "G-buffer for the changed displacement settings unavailable (%d); the earlier one stays\n",
                   int(result));
      primaryReliefOut = reliefSettingsOff;
      return;
    }
    // (The pipeline service keeps the earlier ones: a frame may still use them.)
    for (const unsigned i : {0u, 2u, 3u, 4u, 5u})
      primaryPipeline[i] = next[i];
    primaryReliefOut = reliefSettingsOff;
  }

  void PathTracer::Gpu::destroyPrimaryRecording(PrimaryRecording &recording) {
    for (auto pool : recording.pools)
      vkDestroyCommandPool(device, pool, nullptr);
    recording = {};
  }

  void PathTracer::Gpu::recordPrimary(VkCommandBuffer command, bool rasterPrimary) {
    if (rasterPrimary)
      updatePrimaryPipelines();
    if (!rasterPrimary) {
      // Ray-primary tracing still writes previous-position and metering guides.
      // Keep every descriptor valid, including write access from first use.
      if (!primaryInitialized) {
        VkImageMemoryBarrier transitions[9] = {};
        for (unsigned i = 0; i < 9; ++i)
          transitions[i] = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                            .image = i < 8 ? primary[i]->handle : viewEffects->handle,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 9, transitions);
        primaryInitialized = true;
      }
      if (!upscaler)
        return;
    } else if (!primaryInitialized) {
      // The render pass gives the attachments their layout; the view effects
      // are no attachment, and the composite's set holds them from the first
      // frame, written or not.
      const VkImageMemoryBarrier transition{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .image = viewEffects->handle,
                                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &transition);
      primaryInitialized = true;
    }
    // The G-buffer, the same at the geometry's size (TraceOptions::lightingScale),
    // then the stable depth, which leaves the display's depth buffer.
    for (unsigned step = 0; step < 3; ++step) {
      const bool geometryPass = step == 1;
      const unsigned pass = step == 2 ? 1 : 0;
      if (!rasterPrimary && !pass)
        continue;
      if (geometryPass && !geometryFramebuffer)
        continue;
      // Lit below the geometry's resolution: the lighting's G-buffer is taken
      // from the geometry's below instead of rasterized (lightingScaleDebug 5
      // rasterizes it).
      const bool picked = geometryFramebuffer && geometryPick && pickPrimary;
      if (step == 0 && picked)
        continue;
      const VkExtent2D size = pass ? displayExtent : geometryPass ? geometryExtent : extent;
      const unsigned colors = pass ? 1 : primaryColors;
      // Pass 1 rasterizes the opaque draws again at output resolution for the
      // compositor's stable depth.
      gpu::GpuScope scope(command,
                          pass           ? "Stable depth (raster, output res)"
                          : geometryPass ? "Geometry G-buffer (raster, above the lighting's res)"
                                         : "Primary G-buffer (raster)",
                          size);
      const auto framebuffer = geometryPass ? geometryFramebuffer : primaryFramebuffer[pass];
      VkClearValue clear[primaryColors + 1] = {};
      if (pass)
        clear[0].color.float32[0] = 1;
      // Reverse depth keeps floating-point precision at distant close layers.
      // The color depth output remains forward-Z for the retained raster pass.
      clear[colors].depthStencil.depth = 0;
      VkRenderPassBeginInfo begin{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = primaryPass[pass],
                                  .framebuffer = framebuffer,
                                  .renderArea = {{0, 0}, size},
                                  .clearValueCount = colors + 1,
                                  .pClearValues = clear};
      VkViewport viewport{0, 0, float(size.width), float(size.height), 0, 1};
      VkRect2D scissor{{0, 0}, size};
      // View models (PrimaryDraw::viewModel) are drawn after everything else
      // on a cleared depth buffer: in front of the scene whatever reaches into
      // their space, ordered among themselves by their own depth (see
      // gbuffer.vert), and seen nearer than the world camera's near plane.
      // Backdrops (remixapi_InstanceInfoBackdropEXT) in the G-buffer, as a game
      // draws its world over a 3D skybox: first the backdrop (phase 2) in a
      // sliver at the far end of the depth range, ordered among itself; then
      // the portals' depth (phase 1) in the rest of the range, which the world
      // shares; then the world (phase 0), over the backdrop wherever it is not
      // behind a portal. (The sliver has the precision of the whole range:
      // reverse depth is stored in floating point.) The stable depth pass
      // draws neither portals nor the backdrop behind them.
      constexpr float backdropDepth = 1.0f / 1048576;
      bool backdrops = false;
      for (size_t i = 0, all = primaryCount(); i < all && !backdrops; ++i)
        backdrops = primaryDraw(i).backdrop != 0;
      // Frustum culling (REMIX_PRIMARY_FRUSTUM_CULL=0 turns it off), as the
      // raster backend's: a draw whose instance lies outside the view is not
      // recorded. Conservative: the geometry's object-space box against the
      // four side planes, with a margin for the jitter, and the eye plane.
      // Not for view models and backdrops (drawn with their own projection or
      // depth range) nor geometry that deforms (its box is the last build's).
      static const bool cullEnabled = [] {
        const char *value = std::getenv("REMIX_PRIMARY_FRUSTUM_CULL");
        return !value || value[0] != '0';
      }();
      const auto &view = pendingCamera;
      const auto outsideView = [&](const PrimaryDraw &draw) {
        if (!cullEnabled || !draw.bounded || draw.viewModel || draw.backdrop)
          return false;
        const auto &model = draw.model;
        float m[16];
        for (int column = 0; column < 4; ++column)
          for (int row = 0; row < 4; ++row)
            m[column * 4 + row] = view[row] * model[column * 4] + view[4 + row] * model[column * 4 + 1] +
                                  view[8 + row] * model[column * 4 + 2] + view[12 + row] * model[column * 4 + 3];
        uint32_t outside = 31;
        for (int corner = 0; corner < 8 && outside; ++corner) {
          const float p[3] = {corner & 1 ? draw.high[0] : draw.low[0], corner & 2 ? draw.high[1] : draw.low[1],
                              corner & 4 ? draw.high[2] : draw.low[2]};
          const float x = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
          const float y = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
          const float w = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
          if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w))
            return false;
          const float edge = w + .02f * std::abs(w);
          outside &= uint32_t(x < -edge) | uint32_t(x > edge) << 1 | uint32_t(y < -edge) << 2 | uint32_t(y > edge) << 3 |
                     uint32_t(w <= 0) << 4;
        }
        return outside != 0;
      };
      static const bool earlyDepth = [] {
        const char *value = std::getenv("REMIX_PRIMARY_EARLY_DEPTH");
        return !value || value[0] != '0';
      }();
      auto record = [&](VkCommandBuffer target, size_t first, size_t last, bool viewModels = false, unsigned phase = 0) {
        VkViewport ranged = viewport;
        if (backdrops && !pass && !viewModels) {
          ranged.minDepth = phase == 2 ? 0 : backdropDepth;
          ranged.maxDepth = phase == 2 ? backdropDepth * 0.999f : 1;
        }
        vkCmdSetViewport(target, 0, 1, &ranged);
        vkCmdSetScissor(target, 0, 1, &scissor);
        // The G-buffer tests depth before it shades (REMIX_PRIMARY_EARLY_DEPTH=0:
        // after, as its one pipeline does, which shades every fragment drawn).
        // Surfaces that may discard first leave their depth (stage 1); then
        // every draw in its order (stage 2), those at equal depth without
        // writing it: what is last among coplanar draws stays last.
        const bool early = earlyDepth && !pass && phase != 1;
        vkCmdBindDescriptorSets(target, VK_PIPELINE_BIND_POINT_GRAPHICS, primaryLayout, 0, 1, &set, 0, nullptr);
        if (viewModels) {
          const VkClearAttachment depth{
              .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .colorAttachment = 0, .clearValue = {.depthStencil = {0, 0}}};
          const VkClearRect rect{scissor, 0, 1};
          vkCmdClearAttachments(target, 1, &depth, 1, &rect);
        }
        for (unsigned stage = early ? 1 : 0; stage < (early ? 3u : 1u); ++stage) {
        VkPipeline bound = VK_NULL_HANDLE;
        for (size_t i = first; i < last; ++i) {
          const auto &draw = primaryDraw(i);
          if ((pass && draw.blended) || draw.viewModel != viewModels || draw.reflectionOnly)
            continue;
          const bool solid = draw.solid;
          if (stage == 1 && solid)
            continue;
          const VkPipeline wanted =
              primaryPipeline[stage == 1 ? 4 : stage == 2 ? (solid ? 3 : 5) : phase == 1 ? 2 : pass];
          if (wanted != bound)
            vkCmdBindPipeline(target, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = wanted);
          if (pass ? draw.backdrop >= 2
                   : backdrops && !viewModels &&
                         (phase == 0 ? draw.backdrop != 0 : phase == 1 ? draw.backdrop != 3 : draw.backdrop != 1 && draw.backdrop != 2))
            continue;
          if (outsideView(draw))
            continue;
          // (Bit 2: the depth range is a part of the whole; see gbuffer.frag worldDepth.)
          const float *jitter = geometryPass ? geometryJitter : temporalFrame.jitter;
          PrimaryPush push{draw.model,
                           {pass ? 0.f : jitter[0], pass ? 0.f : jitter[1]},
                           draw.surfaceIndex,
                           pass | uint32_t(draw.viewModel) << 1 | (backdrops && !pass && !viewModels ? 4u : 0u),
                           primaryReverseDepth};
          if (geometryPass)
            push.geometry = {displayExtent.height && size.height < displayExtent.height
                                 ? float(size.height) / float(displayExtent.height)
                                 : 1.f,
                             float(size.width), float(size.height), 0.f};
          vkCmdPushConstants(target, primaryLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(push), &push);
          vkCmdDraw(target, draw.count, 1, 0, 0);
        }
        }
      };
      // The same commands in the same order; thousands of draws are split
      // into contiguous ranges recorded concurrently as secondary buffers.
      const size_t count = primaryCount();
      bool viewModels = false;
      for (size_t i = 0; i < count && !viewModels; ++i)
        viewModels = primaryDraw(i).viewModel;
      // (The geometry pass is recorded inline: the secondary buffers are the two passes'.)
      const size_t tasks =
          !geometryPass && workers && count >= 4096 ? std::min<size_t>(workers->threads(), (count + 2047) / 2048) : 0;
      vkCmdBeginRenderPass(command, &begin,
                           tasks ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
      if (tasks) {
        auto &recording = primaryRecording;
        if (!recording.reset) {
          for (auto pool : recording.pools)
            check(vkResetCommandPool(device, pool, 0));
          recording.reset = true;
        }
        while (recording.pools.size() < tasks) {
          const VkCommandPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                             .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                             .queueFamilyIndex = queueFamily};
          VkCommandPool pool = VK_NULL_HANDLE;
          check(vkCreateCommandPool(device, &info, nullptr, &pool));
          recording.pools.push_back(pool);
          const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                     .commandPool = pool,
                                                     .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
                                                     .commandBufferCount = 2};
          VkCommandBuffer buffers[2] = {};
          check(vkAllocateCommandBuffers(device, &allocate, buffers));
          recording.buffers.insert(recording.buffers.end(), buffers, buffers + 2);
        }
        std::vector<VkCommandBuffer> secondaries(tasks);
        VkCommandBuffer &viewModelBuffer = recording.viewModel[pass];
        if (viewModels && !viewModelBuffer) {
          const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                     .commandPool = recording.pools[0],
                                                     .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
                                                     .commandBufferCount = 1};
          check(vkAllocateCommandBuffers(device, &allocate, &viewModelBuffer));
        }
        workers->run(tasks, [&](size_t task) {
          const auto target = recording.buffers[task * 2 + pass];
          const VkCommandBufferInheritanceInfo inheritance{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
                                                           .renderPass = primaryPass[pass],
                                                           .subpass = 0,
                                                           .framebuffer = primaryFramebuffer[pass]};
          const VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = gpu::frameCommandUsage |
                                                       VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                              .pInheritanceInfo = &inheritance};
          check(vkBeginCommandBuffer(target, &info));
          record(target, count * task / tasks, count * (task + 1) / tasks);
          check(vkEndCommandBuffer(target));
          secondaries[task] = target;
        });
        if (viewModels) {
          const VkCommandBufferInheritanceInfo inheritance{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
                                                           .renderPass = primaryPass[pass],
                                                           .subpass = 0,
                                                           .framebuffer = primaryFramebuffer[pass]};
          const VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = gpu::frameCommandUsage |
                                                       VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                              .pInheritanceInfo = &inheritance};
          check(vkBeginCommandBuffer(viewModelBuffer, &info));
          record(viewModelBuffer, 0, count, true);
          check(vkEndCommandBuffer(viewModelBuffer));
        }
        if (backdrops && !pass) {
          // The backdrop, then the portals, before every range of the world.
          VkCommandBuffer &backdropBuffer = recording.backdrop;
          if (!backdropBuffer) {
            const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                       .commandPool = recording.pools[0],
                                                       .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
                                                       .commandBufferCount = 1};
            check(vkAllocateCommandBuffers(device, &allocate, &backdropBuffer));
          }
          const VkCommandBufferInheritanceInfo inheritance{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
                                                           .renderPass = primaryPass[pass],
                                                           .subpass = 0,
                                                           .framebuffer = primaryFramebuffer[pass]};
          const VkCommandBufferBeginInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = gpu::frameCommandUsage |
                                                       VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                              .pInheritanceInfo = &inheritance};
          check(vkBeginCommandBuffer(backdropBuffer, &info));
          record(backdropBuffer, 0, count, false, 2);
          record(backdropBuffer, 0, count, false, 1);
          check(vkEndCommandBuffer(backdropBuffer));
          secondaries.insert(secondaries.begin(), backdropBuffer);
        }
        if (viewModels)
          secondaries.push_back(viewModelBuffer);
        vkCmdExecuteCommands(command, uint32_t(secondaries.size()), secondaries.data());
      } else {
        if (backdrops && !pass) {
          record(command, 0, count, false, 2);
          record(command, 0, count, false, 1);
        }
        record(command, 0, count);
        if (viewModels)
          record(command, 0, count, true);
      }
      vkCmdEndRenderPass(command);
      if (geometryPass && picked) {
        // Each of the lighting's pixels is the geometry pixel at its centre:
        // with the lighting's jitter the geometry's (rendering.cpp), the point
        // it samples to within half a geometry pixel.
        gpu::GpuScope pickScope(command, "Lighting G-buffer (from the geometry's)", extent);
        VkImageMemoryBarrier barriers[2 * primaryColors] = {};
        for (unsigned i = 0; i < primaryColors; ++i) {
          barriers[i] = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                         .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                         .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                         .image = geometry[i]->handle,
                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
          auto &write = barriers[primaryColors + i];
          write = barriers[i];
          write.srcAccessMask = 0;
          write.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          write.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
          write.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          write.image = primary[i >= 4 ? i + 1 : i]->handle;
        }
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 2 * primaryColors, barriers);
        for (unsigned i = 0; i < primaryColors; ++i) {
          const VkImageBlit region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .srcOffsets = {{0, 0, 0},
                                                  {int32_t(geometryExtent.width), int32_t(geometryExtent.height), 1}},
                                   .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .dstOffsets = {{0, 0, 0}, {int32_t(extent.width), int32_t(extent.height), 1}}};
          vkCmdBlitImage(command, geometry[i]->handle, VK_IMAGE_LAYOUT_GENERAL, primary[i >= 4 ? i + 1 : i]->handle,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
        }
        for (unsigned i = 0; i < primaryColors; ++i) {
          barriers[i] = barriers[primaryColors + i];
          barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, primaryColors, barriers);
      }
    }
    primaryInitialized = true;
  }
} // namespace remix
