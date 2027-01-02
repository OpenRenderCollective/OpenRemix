/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "runtime/flow_targets.h"
#include "runtime/runtime.h"
#include "forward/probes/cube_storage.h"
#include "platform/frame_commands.h"
#include "upscale/ngx.h"
#include "upscale/xess.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace remix {
  namespace {
    constexpr const char *kRequiredDeviceExtensions[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    };

    bool succeeded(VkResult result) { return result == VK_SUCCESS; }
  } // namespace

  remixapi_ErrorCode RemixNativeRuntime::createInstance() {
    std::vector<const char *> extensions =
        m_headless ? std::vector<const char *>{} : m_window.getVulkanInstanceExtensions();
    if (!m_headless && extensions.empty()) {
      return REMIXAPI_ERROR_CODE_HRESULT_DXVK_INSTANCE_EXTENSION_FAIL;
    }

    m_ngx = std::make_shared<upscale::Ngx>();
    const auto ngxExtensions = m_ngx->instanceExtensions();
    for (const auto &extension : ngxExtensions)
      if (std::none_of(extensions.begin(), extensions.end(), [&](auto p) { return extension == p; }))
        extensions.push_back(extension.c_str());
    // Debug labels name GPU timer passes in Nsight and RenderDoc (gpu_timers.h).
    uint32_t available = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &available, nullptr);
    std::vector<VkExtensionProperties> availableExtensions(available);
    vkEnumerateInstanceExtensionProperties(nullptr, &available, availableExtensions.data());
    // HDR10 output's ST.2084 swapchain colour space (runtime/hdr_output.h).
    m_swapchainColorSpace =
        !m_headless && std::any_of(availableExtensions.begin(), availableExtensions.end(), [](const auto &e) {
          return std::strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0;
        });
    if (m_swapchainColorSpace && std::none_of(extensions.begin(), extensions.end(), [](auto p) {
          return std::strcmp(p, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0;
        }))
      extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    if (std::any_of(
            availableExtensions.begin(), availableExtensions.end(),
            [](const auto &e) { return std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0; }) &&
        std::none_of(extensions.begin(), extensions.end(),
                     [](auto p) { return std::strcmp(p, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0; }))
      extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    uint32_t loaderVersion = VK_API_VERSION_1_1;
    if (auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")))
      enumerate(&loaderVersion);
    // XeSS (Windows) asks for a newer instance where its library is packaged.
    m_instanceApiVersion =
        std::min(loaderVersion, std::max(uint32_t(VK_API_VERSION_1_2), upscale::xess::instanceApiVersion()));
    const VkApplicationInfo applicationInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Remix Shell",
        .applicationVersion = VK_MAKE_API_VERSION(0, 0, 1001, 0),
        .pEngineName = "Remix Shell",
        .engineVersion = VK_MAKE_API_VERSION(0, 0, 1001, 0),
        .apiVersion = m_instanceApiVersion,
    };
    const char *validationLayer = "VK_LAYER_KHRONOS_validation";
    const bool validation = std::getenv("REMIX_VULKAN_VALIDATION") != nullptr;
    const VkInstanceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &applicationInfo,
        .enabledLayerCount = validation ? 1u : 0u,
        .ppEnabledLayerNames = validation ? &validationLayer : nullptr,
        .enabledExtensionCount = static_cast<uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    // OpenXR: the XR runtime makes the instance, adding what it needs.
    if (m_xr && m_xr->hasInstance()) {
      if (m_xr->createVulkanInstance(createInfo, m_instance) == VK_SUCCESS)
        return REMIXAPI_ERROR_CODE_SUCCESS;
      SDL_Log("OpenRemix XR: the XR runtime could not create the Vulkan instance; continuing without XR");
      m_xr.reset();
      m_instance = VK_NULL_HANDLE;
    }
    return vkCreateInstance(&createInfo, nullptr, &m_instance) == VK_SUCCESS
               ? REMIXAPI_ERROR_CODE_SUCCESS
               : REMIXAPI_ERROR_CODE_HRESULT_VK_CREATE_INSTANCE_FAIL;
  }

  remixapi_ErrorCode RemixNativeRuntime::selectPhysicalDevice(QueueSelection &selection) const {
    uint32_t deviceCount = 0;
    if (!succeeded(vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr)) || deviceCount == 0) {
      return REMIXAPI_ERROR_CODE_HRESULT_NO_REQUIRED_GPU_FEATURES;
    }

    std::vector<VkPhysicalDevice> devices(deviceCount);
    if (!succeeded(vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data()))) {
      return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    }

    // OpenXR: the headset's GPU only.
    const VkPhysicalDevice xrDevice = m_xr && m_xr->hasInstance() ? m_xr->physicalDevice(m_instance) : VK_NULL_HANDLE;
    int bestScore = std::numeric_limits<int>::min();
    for (VkPhysicalDevice device : devices) {
      if (!m_headless && !supportsDeviceExtension(device, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        continue;
      }
      if (xrDevice && device != xrDevice)
        continue;

      uint32_t familyCount = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
      std::vector<VkQueueFamilyProperties> families(familyCount);
      vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());

      for (uint32_t family = 0; family < familyCount; family++) {
        VkBool32 supportsPresent = m_headless;
        if (!m_headless)
          vkGetPhysicalDeviceSurfaceSupportKHR(device, family, m_surface, &supportsPresent);
        const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT;
        if ((families[family].queueFlags & required) != required || !supportsPresent) {
          continue;
        }

        VkPhysicalDeviceProperties properties = {};
        vkGetPhysicalDeviceProperties(device, &properties);
        int score = (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 100 : 0) +
                    ((families[family].queueFlags & VK_QUEUE_COMPUTE_BIT) ? 1 : 0);
        if (score > bestScore) {
          bestScore = score;
          selection.physicalDevice = device;
          selection.family = family;
        }
      }
    }

    return selection.physicalDevice != VK_NULL_HANDLE ? REMIXAPI_ERROR_CODE_SUCCESS
                                                      : REMIXAPI_ERROR_CODE_HRESULT_GRAPHICS_QUEUE_FAMILY_MISSING;
  }

  remixapi_ErrorCode RemixNativeRuntime::createDevice(const QueueSelection &selection) {
    constexpr float kQueuePriority = 1.0f;
    const VkDeviceQueueCreateInfo queueInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = selection.family,
        .queueCount = 1,
        .pQueuePriorities = &kQueuePriority,
    };
    std::vector<const char *> extensions(std::begin(kRequiredDeviceExtensions), std::end(kRequiredDeviceExtensions));
#if defined(__linux__) || defined(_WIN32)
    // Flow's bricks, in memory that its device and this one share.
    m_flowSharing = supportsDeviceExtension(selection.physicalDevice, FlowTargets::extension());
    if (m_flowSharing && !m_headless)
      extensions.push_back(FlowTargets::extension());
    if (m_headless) {
      extensions.clear();
#if defined(_WIN32)
      // Spelled out: the *_WIN32_EXTENSION_NAME macros need VK_USE_PLATFORM_WIN32_KHR.
      constexpr const char *kSharedFrameExtensions[] = {"VK_KHR_external_memory_win32",
                                                        "VK_KHR_external_semaphore_win32"};
#else
      constexpr const char *kSharedFrameExtensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                                                        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
#endif
      for (const char *extension : kSharedFrameExtensions) {
        if (!supportsDeviceExtension(selection.physicalDevice, extension))
          return REMIXAPI_ERROR_CODE_FEATURE_UNAVAILABLE;
        extensions.push_back(extension);
      }
    }
#endif
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(selection.physicalDevice, &properties);
    VkPhysicalDeviceRayQueryFeaturesKHR ray = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &ray};
    VkPhysicalDeviceVulkan12Features vulkan12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                                 .pNext = &acceleration};
    VkPhysicalDeviceVulkan11Features vulkan11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                                 .pNext = &vulkan12};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &vulkan11};
    m_traceUnavailable.clear();
    auto missing = [&](bool supported, const char *name) {
      if (!supported) {
        if (!m_traceUnavailable.empty())
          m_traceUnavailable += ", ";
        m_traceUnavailable += name;
      }
    };
    const bool version12 = m_instanceApiVersion >= VK_API_VERSION_1_2 && properties.apiVersion >= VK_API_VERSION_1_2;
    missing(version12, "Vulkan 1.2");
    const char *traceExtensions[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                     VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
    // Without them (or the features below) the path tracer traverses
    // structures built on the CPU: hardwareRays stays false.
    bool extensionsSupported = true;
    for (const char *extension : traceExtensions)
      extensionsSupported &= supportsDeviceExtension(selection.physicalDevice, extension);
    bool hardwareRays = false;
    uint32_t queueCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(selection.physicalDevice, &queueCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(queueCount);
    vkGetPhysicalDeviceQueueFamilyProperties(selection.physicalDevice, &queueCount, queues.data());
    {
      VkFormatProperties color{}, depth{};
      vkGetPhysicalDeviceFormatProperties(selection.physicalDevice, VK_FORMAT_R16G16B16A16_SFLOAT, &color);
      vkGetPhysicalDeviceFormatProperties(selection.physicalDevice, VK_FORMAT_D32_SFLOAT, &depth);
      const auto colorFeatures = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
      const auto depthFeatures = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
      // Never in a build without the backend (-Dforward=false).
      m_forwardSupported = REMIX_HAS_FORWARD && (queues[selection.family].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                           (color.optimalTilingFeatures & colorFeatures) == colorFeatures &&
                           (depth.optimalTilingFeatures & depthFeatures) == depthFeatures &&
                           properties.limits.maxPerStageDescriptorStorageBuffers >= 4 &&
                           properties.limits.maxDescriptorSetStorageBuffers >= 4 &&
                           properties.limits.maxComputeWorkGroupSize[0] >= 64 &&
                           properties.limits.maxComputeWorkGroupInvocations >= 64;
    }
    missing((queues[selection.family].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0, "graphics/compute/present queue");
    if (version12) {
      if (!extensionsSupported)
        vulkan12.pNext = nullptr;
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &features);
      hardwareRays = extensionsSupported && acceleration.accelerationStructure && ray.rayQuery;
      missing(vulkan12.bufferDeviceAddress, "bufferDeviceAddress");
      missing(features.features.shaderInt64, "shaderInt64");
      missing(vulkan12.shaderSampledImageArrayNonUniformIndexing, "nonuniform sampled-image indexing");
      missing(properties.limits.maxPerStageDescriptorSamplers >= PathTracer::textureLimit &&
                  properties.limits.maxPerStageDescriptorSampledImages >= PathTracer::textureLimit &&
                  properties.limits.maxDescriptorSetSamplers >= PathTracer::textureLimit &&
                  properties.limits.maxDescriptorSetSampledImages >= PathTracer::textureLimit,
              "4096 sampled-image descriptors");
      missing(properties.limits.maxPerStageResources >= PathTracer::textureLimit + 14, "4110 compute-stage resources");
      missing(properties.limits.maxPerStageDescriptorStorageImages >= 10 &&
                  properties.limits.maxDescriptorSetStorageImages >= 10,
              "ten tracing storage images");
      missing(properties.limits.maxColorAttachments >= 6 && properties.limits.maxFragmentOutputAttachments >= 6,
              "six G-buffer color attachments");
      for (auto targetFormat : {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_FORMAT_R32_SFLOAT}) {
        VkFormatProperties target;
        vkGetPhysicalDeviceFormatProperties(selection.physicalDevice, targetFormat, &target);
        const auto required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        missing((target.optimalTilingFeatures & required) == required, "G-buffer attachment/storage format");
      }
      VkFormatProperties stateFormat;
      vkGetPhysicalDeviceFormatProperties(selection.physicalDevice, VK_FORMAT_R32G32B32A32_UINT, &stateFormat);
      missing((stateFormat.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0,
              "RGBA32UI tracing state storage");
      if (hardwareRays) {
        VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationProperties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 tracingProperties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                                         .pNext = &accelerationProperties};
        vkGetPhysicalDeviceProperties2(selection.physicalDevice, &tracingProperties);
        hardwareRays = accelerationProperties.maxPerStageDescriptorAccelerationStructures >= 2 &&
                       accelerationProperties.maxDescriptorSetAccelerationStructures >= 2;
      }
      VkFormatProperties format;
      vkGetPhysicalDeviceFormatProperties(selection.physicalDevice, VK_FORMAT_R32G32B32A32_SFLOAT, &format);
      missing((format.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0, "RGBA32F storage images");
      missing((format.optimalTilingFeatures &
               (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) ==
                  (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT),
              "RGBA32F sky attachment blending");
    }
    // REMIX_SOFTWARE_RAY_QUERY: 0 never traces without ray queries; 1 traces
    // in software on a device that has them too (comparison and diagnosis).
    const char *softwareChoice = std::getenv("REMIX_SOFTWARE_RAY_QUERY");
    if (!hardwareRays && softwareChoice && !std::strcmp(softwareChoice, "0"))
      missing(false, "ray queries (VK_KHR_acceleration_structure, VK_KHR_ray_query)");
    m_traceSupported = m_traceUnavailable.empty();
    m_softwareRayQuery = m_traceSupported && (!hardwareRays || (softwareChoice && !std::strcmp(softwareChoice, "1")));
    if (m_softwareRayQuery) {
      SDL_Log("Path tracing without ray queries: acceleration structures built on the CPU");
      // A device without ray-tracing hardware has no matrix hardware for the
      // DLSS networks either: Ray Reconstruction and Super Resolution took 81
      // and 26 ms of a 116 ms frame on a Quadro T1000 where NRD and FSR 3.1
      // take 1.3 and 0.7. Defaults only: a profile or the game still chooses.
      m_profiles.setDefault("rtx.native.pathtrace.dlssRayReconstruction", "0");
      m_profiles.setDefault("rtx.native.pathtrace.upscaler", "fsr31");
      // Its driver takes minutes for each of the unoptimized software stages:
      // the other configurations' pipelines compile when they are asked for.
      m_profiles.setDefault("rtx.native.pathtrace.precompileConfigurations", "0");
    }
    m_forwardRaySupported = m_forwardSupported && hardwareRays && vulkan12.bufferDeviceAddress;
    m_denoiseCapabilities = denoise::capabilities(selection.physicalDevice);
    const bool sharcSupported = REMIX_HAS_SHARC && m_traceSupported && vulkan11.storageBuffer16BitAccess &&
                                vulkan12.shaderFloat16 && vulkan12.shaderBufferInt64Atomics;
    // The NUMOS sky's shaders use scalar block layout and storage images of
    // the extended formats, some declared without a format.
    VkPhysicalDeviceFeatures skyFeatures{};
    vkGetPhysicalDeviceFeatures(selection.physicalDevice, &skyFeatures);
    m_skyUnavailable = !m_traceSupported                                   ? m_traceUnavailable
                       : m_softwareRayQuery                                ? "ray queries"
                       : !vulkan12.scalarBlockLayout                       ? "scalar block layout"
                       : !skyFeatures.shaderStorageImageExtendedFormats    ? "extended storage image formats"
                       : !skyFeatures.shaderStorageImageReadWithoutFormat  ? "storage image reads without format"
                       : !skyFeatures.shaderStorageImageWriteWithoutFormat ? "storage image writes without format"
                                                                           : "";
    features.features = {};
    vulkan11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &vulkan12};
    vulkan12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                .pNext = hardwareRays ? &acceleration : nullptr};
    acceleration = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &ray};
    ray = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    m_rayQueries = hardwareRays && (m_traceSupported || m_forwardRaySupported);
    if (m_traceSupported || m_forwardRaySupported) {
      if (hardwareRays) {
        extensions.insert(extensions.end(), std::begin(traceExtensions), std::end(traceExtensions));
        acceleration.accelerationStructure = ray.rayQuery = VK_TRUE;
      }
      vulkan12.bufferDeviceAddress = VK_TRUE;
      if (m_traceSupported) {
        features.features.shaderInt64 = VK_TRUE;
        vulkan12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
      }
      if (sharcSupported) {
        vulkan11.storageBuffer16BitAccess = VK_TRUE;
        vulkan12.shaderFloat16 = vulkan12.shaderBufferInt64Atomics = VK_TRUE;
      }
      if (m_skyUnavailable.empty()) {
        vulkan12.scalarBlockLayout = VK_TRUE;
        features.features.shaderStorageImageExtendedFormats = VK_TRUE;
        features.features.shaderStorageImageReadWithoutFormat = VK_TRUE;
        features.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
      }
    }
    if (m_denoiseCapabilities.taaSupported) {
      features.features.shaderStorageImageExtendedFormats = VK_TRUE;
      VkPhysicalDeviceFeatures available{};
      vkGetPhysicalDeviceFeatures(selection.physicalDevice, &available);
      // FSR's output shader uses unformatted writes, independently of NRD;
      // its frame generation also reads the generated frame that way.
      features.features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
      features.features.shaderStorageImageReadWithoutFormat = available.shaderStorageImageReadWithoutFormat;
    }
    if (m_denoiseCapabilities.reblurShSupported) {
      features.features.shaderStorageImageReadWithoutFormat = VK_TRUE;
      features.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    }
    // BC sampling for "Keep BC textures compressed". The setting can change at
    // runtime, so the feature is enabled whenever supported; enabling it alone
    // changes no rendering.
    {
      VkPhysicalDeviceFeatures available{};
      vkGetPhysicalDeviceFeatures(selection.physicalDevice, &available);
      m_textureCompression = available.textureCompressionBC == VK_TRUE;
      // The OpenXR eye resolve's exposure calibration counts from fragments.
      features.features.fragmentStoresAndAtomics = available.fragmentStoresAndAtomics;
      m_fragmentAtomics = available.fragmentStoresAndAtomics == VK_TRUE;
      features.features.textureCompressionBC = available.textureCompressionBC;
      // Material samplers filter anisotropically wherever supported (raster
      // and traced surfaces with UV gradients; see RasterRenderer::Gpu).
      features.features.samplerAnisotropy = available.samplerAnisotropy;
      // Line polygon mode for wireframe instances (remixapi_InstanceInfoWireframeEXT).
      features.features.fillModeNonSolid = available.fillModeNonSolid;
      // Query capability alone changes no rendering. Private Forward diagnostics
      // allocate query pools only when explicitly requested.
      features.features.pipelineStatisticsQuery = available.pipelineStatisticsQuery;
      features.features.occlusionQueryPrecise = available.occlusionQueryPrecise;
    }
    // Physical-device queries need only support, not device enablement.
    m_memoryBudget = m_instanceApiVersion >= VK_API_VERSION_1_1 &&
                     supportsDeviceExtension(selection.physicalDevice, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (!m_traceSupported)
      features.pNext = nullptr;
    const auto ngxExtensions = m_ngx->deviceExtensions(m_instance, selection.physicalDevice);
    if (m_ngx->capabilities().sdk) {
      // NGX initialization can create its own shaders even when the renderer's
      // temporal descriptor limits are unavailable. Enable supported image
      // access features independently of NRD/FSR capability checks.
      VkPhysicalDeviceFeatures available{};
      vkGetPhysicalDeviceFeatures(selection.physicalDevice, &available);
      features.features.shaderStorageImageExtendedFormats = available.shaderStorageImageExtendedFormats;
      features.features.shaderStorageImageReadWithoutFormat = available.shaderStorageImageReadWithoutFormat;
      features.features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
    }
    for (const auto &extension : ngxExtensions)
      if (std::none_of(extensions.begin(), extensions.end(), [&](auto p) { return extension == p; }))
        extensions.push_back(extension.c_str());
    const bool pipelineFeedback =
        supportsDeviceExtension(selection.physicalDevice, VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
    if (pipelineFeedback)
      extensions.push_back(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
    // Dev aid (REMIX_PIPELINE_STATISTICS=1): compiled pipelines' register
    // counts and spills in the compile report (pipelines.request). The flag
    // changes the pipelines' driver cache keys, so it stays off otherwise.
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR executables{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    const char *statisticsSwitch = std::getenv("REMIX_PIPELINE_STATISTICS");
    const bool pipelineStatistics =
        statisticsSwitch && *statisticsSwitch && *statisticsSwitch != '0' &&
        supportsDeviceExtension(selection.physicalDevice, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    if (pipelineStatistics) {
      extensions.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
      executables.pipelineExecutableInfo = VK_TRUE;
      executables.pNext = features.pNext;
      features.pNext = &executables;
    }
    // NVIDIA Reflex. Its sleep is signalled on a timeline semaphore (core in
    // Vulkan 1.2, enabled through the 1.2 features the tracer's chain holds).
    VkPhysicalDevicePresentIdFeaturesKHR presentId = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    m_presentIdSupported = false;
    m_lowLatencySupported = !m_headless && m_traceSupported && m_instanceApiVersion >= VK_API_VERSION_1_2 &&
                            supportsDeviceExtension(selection.physicalDevice, VK_NV_LOW_LATENCY_2_EXTENSION_NAME) &&
                            supportsDeviceExtension(selection.physicalDevice, VK_KHR_PRESENT_ID_EXTENSION_NAME);
    if (m_lowLatencySupported) {
      // low_latency2 depends on present_id even when this frame's Reflex mode
      // is off. The ID feature is what ties a frame's markers to its present
      // (presentImages): without it the driver paced the host on markers it
      // could match to no present, and held it for longer than the GPU needed.
      {
        VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                               .pNext = &presentId};
        vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
        if (presentId.presentId) {
          m_presentIdSupported = true;
          presentId.pNext = features.pNext;
          features.pNext = &presentId;
        }
      }
      if (std::none_of(extensions.begin(), extensions.end(),
                       [](auto p) { return std::strcmp(p, VK_KHR_PRESENT_ID_EXTENSION_NAME) == 0; }))
        extensions.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
      vulkan12.timelineSemaphore = VK_TRUE;
      if (std::none_of(extensions.begin(), extensions.end(),
                       [](auto p) { return std::strcmp(p, VK_NV_LOW_LATENCY_2_EXTENSION_NAME) == 0; }))
        extensions.push_back(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
    }
    // AMD Anti-Lag (VK_AMD_anti_lag): the same low latency setting as Reflex,
    // on AMD drivers. Needs only its feature; no swapchain or semaphore state.
    VkPhysicalDeviceAntiLagFeaturesAMD antiLag = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD};
    m_antiLagSupported = false;
    if (!m_headless && !m_lowLatencySupported && m_instanceApiVersion >= VK_API_VERSION_1_1 &&
        supportsDeviceExtension(selection.physicalDevice, VK_AMD_ANTI_LAG_EXTENSION_NAME)) {
      VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &antiLag};
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
      if (antiLag.antiLag) {
        m_antiLagSupported = true;
        extensions.push_back(VK_AMD_ANTI_LAG_EXTENSION_NAME);
        antiLag.pNext = features.pNext;
        features.pNext = &antiLag;
      }
    }
    // VK_EXT_device_fault: what the driver knows about a lost device (the
    // faulting address, its own description), logged by fail().
    VkPhysicalDeviceFaultFeaturesEXT deviceFault = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    m_deviceFault = false;
    if (m_instanceApiVersion >= VK_API_VERSION_1_1 &&
        supportsDeviceExtension(selection.physicalDevice, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
      VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                             .pNext = &deviceFault};
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
      if (deviceFault.deviceFault) {
        m_deviceFault = true;
        deviceFault.deviceFaultVendorBinary = VK_FALSE;
        extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        deviceFault.pNext = features.pNext;
        features.pNext = &deviceFault;
      }
    }
    // Mesa's AMD driver (RADV): subgroups of 32 for the ray tracing stages. It
    // compiles ray query shaders so by itself (rays diverge less in small
    // groups), but one with subgroup operations in groups of 64 for 64. The
    // path queues' ballots are such, and hung there. They work with either
    // size. AMD's own driver keeps its choice: nothing was seen there.
    // REMIX_RAY_SUBGROUP=0: the driver's choice here too.
    VkPhysicalDeviceSubgroupSizeControlFeatures subgroupSize = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    uint32_t raySubgroupSize = 0;
    const char *raySubgroupSwitch = std::getenv("REMIX_RAY_SUBGROUP");
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    if (m_instanceApiVersion >= VK_API_VERSION_1_1 && properties.apiVersion >= VK_API_VERSION_1_2) {
      VkPhysicalDeviceProperties2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
      vkGetPhysicalDeviceProperties2(selection.physicalDevice, &query);
    }
    if (driver.driverID == VK_DRIVER_ID_MESA_RADV && m_traceSupported && !m_softwareRayQuery &&
        !(raySubgroupSwitch && *raySubgroupSwitch == '0') &&
        supportsDeviceExtension(selection.physicalDevice, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
      VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                             .pNext = &subgroupSize};
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
      VkPhysicalDeviceSubgroupSizeControlProperties sizes = {
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
      VkPhysicalDeviceProperties2 limits = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sizes};
      vkGetPhysicalDeviceProperties2(selection.physicalDevice, &limits);
      // (The stages' groups are 64 invocations.)
      if (subgroupSize.subgroupSizeControl && (sizes.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
          sizes.minSubgroupSize <= 32 && sizes.maxSubgroupSize >= 32 && sizes.maxComputeWorkgroupSubgroups >= 2) {
        raySubgroupSize = 32;
        extensions.push_back(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        subgroupSize.computeFullSubgroups = VK_FALSE;
        subgroupSize.pNext = features.pNext;
        features.pNext = &subgroupSize;
      }
    }
    // Frame latency statistics: GPU timestamps on the host's clock
    // (latency::FrameStamps) need calibrated timestamps with the host domain
    // the statistics use. KHR or the EXT it was promoted from.
    const char *calibratedExtension = nullptr;
    {
#if defined(_WIN32)
      constexpr VkTimeDomainKHR hostDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
      constexpr VkTimeDomainKHR hostDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
      const char *name = supportsDeviceExtension(selection.physicalDevice, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
                             ? VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME
                         : supportsDeviceExtension(selection.physicalDevice, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
                             ? VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME
                             : nullptr;
      const bool khr = name && std::strcmp(name, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) == 0;
      const auto domainsOf = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
          !name ? nullptr
          : khr ? vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR")
                : vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
      uint32_t count = 0;
      if (domainsOf && domainsOf(selection.physicalDevice, &count, nullptr) == VK_SUCCESS && count) {
        std::vector<VkTimeDomainKHR> domains(count);
        if (domainsOf(selection.physicalDevice, &count, domains.data()) == VK_SUCCESS &&
            std::find(domains.begin(), domains.end(), VK_TIME_DOMAIN_DEVICE_KHR) != domains.end() &&
            std::find(domains.begin(), domains.end(), hostDomain) != domains.end())
          calibratedExtension = name;
      }
      if (calibratedExtension && std::none_of(extensions.begin(), extensions.end(), [&](auto p) {
            return std::strcmp(p, calibratedExtension) == 0;
          }))
        extensions.push_back(calibratedExtension);
    }
    // Present metering (frame generation): the driver spaces a frame's
    // generated and rendered images itself (presentImages).
    VkPhysicalDevicePresentMeteringFeaturesNV metering = {.sType = presentMeteringFeaturesType};
    m_presentMeteringSupported = false;
    // The diagnostic switch must also omit the device feature, rather than
    // merely disabling metered presents after enabling the extension. Older
    // validation layers may not understand this optional provisional feature.
    const char *meteringOption = std::getenv("REMIX_FG_PRESENT_METERING");
    const bool meteringAllowed = !meteringOption || meteringOption[0] != '0';
    if (meteringAllowed && !m_headless && m_instanceApiVersion >= VK_API_VERSION_1_1 &&
        supportsDeviceExtension(selection.physicalDevice, VK_NV_PRESENT_METERING_EXTENSION_NAME)) {
      VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &metering};
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
      if (metering.presentMetering) {
        m_presentMeteringSupported = true;
        extensions.push_back(VK_NV_PRESENT_METERING_EXTENSION_NAME);
        metering.pNext = features.pNext;
        features.pNext = &metering;
      }
    }
    // Opacity micromaps (rtx.native.pathtrace.opacityMicromaps): optional;
    // their builds synchronize with synchronization2 stages.
    VkPhysicalDeviceOpacityMicromapFeaturesEXT micromap = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
    VkPhysicalDeviceSynchronization2Features synchronization2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, .pNext = &micromap};
    m_opacityMicromaps = false;
    if (m_traceSupported && !m_softwareRayQuery &&
        supportsDeviceExtension(selection.physicalDevice, VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME) &&
        supportsDeviceExtension(selection.physicalDevice, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
      VkPhysicalDeviceFeatures2 available = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                             .pNext = &synchronization2};
      vkGetPhysicalDeviceFeatures2(selection.physicalDevice, &available);
      if (micromap.micromap && synchronization2.synchronization2) {
        m_opacityMicromaps = true;
        micromap = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT,
                    .pNext = features.pNext,
                    .micromap = VK_TRUE};
        synchronization2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
                            .pNext = &micromap,
                            .synchronization2 = VK_TRUE};
        features.pNext = &synchronization2;
        for (const char *extension : {VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME})
          if (std::none_of(extensions.begin(), extensions.end(),
                           [&](auto p) { return std::strcmp(p, extension) == 0; }))
            extensions.push_back(extension);
      }
    }
    // Last: libxess sets fields of the finished chain and links its own
    // structures (upscale/xess.h).
    features.features.imageCubeArray = forward::probes::nativeCubeStorage(selection.physicalDevice);
    void *featureChain = &features;
    const auto xessUnavailable = upscale::xess::enableDevice(m_instance, selection.physicalDevice, m_instanceApiVersion,
                                                             extensions, featureChain);
    const VkDeviceCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = featureChain,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueInfo,
        .enabledExtensionCount = uint32_t(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    };
    // OpenXR: the XR runtime makes the device, adding what it needs.
    const bool xrDevice = m_xr && m_xr->hasInstance();
    if (!succeeded(xrDevice ? m_xr->createVulkanDevice(selection.physicalDevice, createInfo, m_device)
                            : vkCreateDevice(selection.physicalDevice, &createInfo, nullptr, &m_device))) {
      return REMIXAPI_ERROR_CODE_HRESULT_VK_CREATE_DEVICE_FAIL;
    }

    m_ngx->setDevice(m_instance, selection.physicalDevice, m_device);
    upscale::xess::registerDevice(m_device, xessUnavailable);
    m_physicalDevice = selection.physicalDevice;
    vkGetPhysicalDeviceProperties(m_physicalDevice, &m_properties);
    gpu::chooseFrameCommandUsage(m_properties.vendorID);
    m_queueFamily = selection.family;
    vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);
    if (m_lowLatencySupported) {
      m_setLatencySleepMode =
          reinterpret_cast<PFN_vkSetLatencySleepModeNV>(vkGetDeviceProcAddr(m_device, "vkSetLatencySleepModeNV"));
      m_latencySleep = reinterpret_cast<PFN_vkLatencySleepNV>(vkGetDeviceProcAddr(m_device, "vkLatencySleepNV"));
      m_setLatencyMarker =
          reinterpret_cast<PFN_vkSetLatencyMarkerNV>(vkGetDeviceProcAddr(m_device, "vkSetLatencyMarkerNV"));
      // The driver's own per-frame report, for the Latency panel (optional).
      m_getLatencyTimings =
          reinterpret_cast<PFN_vkGetLatencyTimingsNV>(vkGetDeviceProcAddr(m_device, "vkGetLatencyTimingsNV"));
      const VkSemaphoreTypeCreateInfo timeline{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                               .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                               .initialValue = 0};
      const VkSemaphoreCreateInfo semaphore{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &timeline};
      m_latencyValue = 0;
      m_lowLatencySupported = m_setLatencySleepMode && m_latencySleep && m_setLatencyMarker &&
                              vkCreateSemaphore(m_device, &semaphore, nullptr, &m_latencySemaphore) == VK_SUCCESS;
    }
    m_antiLagActive = false;
    m_antiLagUpdate =
        m_antiLagSupported
            ? reinterpret_cast<PFN_vkAntiLagUpdateAMD>(vkGetDeviceProcAddr(m_device, "vkAntiLagUpdateAMD"))
            : nullptr;
    m_antiLagSupported = m_antiLagUpdate != nullptr;
    m_gpuTimers.initialize(m_physicalDevice, m_device, m_queueFamily);
    m_frameStamps.initialize(
        m_physicalDevice, m_device, m_queueFamily,
        !calibratedExtension ? nullptr
        : std::strcmp(calibratedExtension, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) == 0
            ? reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
                  vkGetDeviceProcAddr(m_device, "vkGetCalibratedTimestampsKHR"))
            : reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
                  vkGetDeviceProcAddr(m_device, "vkGetCalibratedTimestampsEXT")));
    m_latencyRecorder.reset();
    // Frames count once their GPU times are in, where there will be any.
    m_latencyRecorder.expectGpu(m_frameStamps.supported() && !m_headless);
    m_pipelines = std::make_unique<pipeline::Service>(m_device, m_properties, pipelineFeedback, pipelineStatistics,
                                                      raySubgroupSize);
    m_hostPasses.initialize(m_physicalDevice, m_device);
    // Ray queries are enabled with tracing.
    m_particles = std::make_unique<particles::Renderer>(m_physicalDevice, m_device, m_rayQueries);
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  bool RemixNativeRuntime::supportsDeviceExtension(VkPhysicalDevice device, const char *name) const {
    uint32_t count = 0;
    if (!succeeded(vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr))) {
      return false;
    }
    std::vector<VkExtensionProperties> extensions(count);
    if (!succeeded(vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data()))) {
      return false;
    }
    return std::any_of(extensions.begin(), extensions.end(),
                       [name](const auto &extension) { return std::strcmp(extension.extensionName, name) == 0; });
  }
} // namespace remix
