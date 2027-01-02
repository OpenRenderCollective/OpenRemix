#include "runtime/pipelines.h"
#include "runtime/pipeline_cache.h"
#include "platform/utf8_path.h"
#include <algorithm>
#include <atomic>
#include <compare>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

namespace remix::pipeline {
  namespace {
    // Keys are length-delimited values. Pointer values and structure padding never
    // enter a key. Nested objects contribute their definitions, not Vulkan handles.
    struct Key {
      std::string bytes;
      template <class T> void add(T value) {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
        bytes.append(reinterpret_cast<const char *>(&value), sizeof(value));
      }
      void blob(const void *data, size_t size) {
        add(uint64_t(size));
        if (size)
          bytes.append(static_cast<const char *>(data), size);
      }
      void add(const std::string &value) { blob(value.data(), value.size()); }
    };
    std::mutex registryMutex;
    std::map<VkDevice, Service::Impl *> registry;
    std::mutex nameMutex;
    std::map<const void *, std::string> codeNames;
    std::set<const void *> permanentCode;
    bool permanent(const void *code) {
      std::lock_guard lock(nameMutex);
      return permanentCode.contains(code);
    }
    std::string codeName(const void *code, size_t bytes) {
      std::lock_guard lock(nameMutex);
      const auto found = codeNames.find(code);
      return found != codeNames.end() ? found->second : std::to_string(bytes) + "-byte module";
    }
    Service::Impl &service(VkDevice device) {
      std::lock_guard lock(registryMutex);
      return *registry.at(device);
    }
    void require(bool valid) {
      if (!valid)
        throw VK_ERROR_FEATURE_NOT_PRESENT;
    }
    // Whether SPIR-V declares ray queries and subgroup operations. Its
    // capabilities are the first instructions after the five header words.
    bool raySubgroups(const uint32_t *code, size_t words) {
      constexpr uint32_t capability = 17, rayQuery = 4472, groupsFirst = 61, groupsLast = 68;
      bool rays = false, groups = false;
      for (size_t i = 5; i + 1 < words && code[i] == (2u << 16 | capability); i += 2) {
        rays |= code[i + 1] == rayQuery;
        groups |= code[i + 1] >= groupsFirst && code[i + 1] <= groupsLast;
      }
      return rays && groups;
    }
    struct Stage {
      VkPipelineShaderStageCreateInfo info{};
      std::string name;
      std::vector<VkSpecializationMapEntry> entries;
      std::vector<uint8_t> data;
      VkSpecializationInfo specialization{};
      VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
      bool hasSubgroup = false;
      // Keeps the module alive until the pipeline has compiled (stageKey).
      mutable std::shared_ptr<void> hold;
      explicit Stage(const VkPipelineShaderStageCreateInfo &source) : info(source), name(source.pName) {
        if (source.pNext) {
          auto *next = static_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *>(source.pNext);
          require(next->sType == subgroup.sType && !next->pNext);
          subgroup = *next;
          hasSubgroup = true;
        }
        if (source.pSpecializationInfo) {
          const auto &s = *source.pSpecializationInfo;
          if (s.mapEntryCount)
            entries.assign(s.pMapEntries, s.pMapEntries + s.mapEntryCount);
          if (s.dataSize)
            data.assign(static_cast<const uint8_t *>(s.pData), static_cast<const uint8_t *>(s.pData) + s.dataSize);
          for (const auto &entry : entries)
            require(entry.offset <= data.size() && entry.size <= data.size() - entry.offset);
        }
      }
      VkPipelineShaderStageCreateInfo bind() {
        specialization = {uint32_t(entries.size()), entries.data(), data.size(), data.data()};
        info.pName = name.c_str();
        info.pSpecializationInfo = entries.empty() ? nullptr : &specialization;
        info.pNext = hasSubgroup ? &subgroup : nullptr;
        return info;
      }
    };
    struct Compute {
      VkComputePipelineCreateInfo info;
      Stage stage;
      explicit Compute(const VkComputePipelineCreateInfo &source) : info(source), stage(source.stage) {
        require(!source.pNext && !source.basePipelineHandle && !(source.flags & VK_PIPELINE_CREATE_DERIVATIVE_BIT));
      }
    };
    struct Graphics {
      VkGraphicsPipelineCreateInfo info;
      std::vector<Stage> stages;
      std::vector<VkPipelineShaderStageCreateInfo> boundStages;
      VkPipelineVertexInputStateCreateInfo vertex{};
      std::vector<VkVertexInputBindingDescription> bindings;
      std::vector<VkVertexInputAttributeDescription> attributes;
      VkPipelineInputAssemblyStateCreateInfo assembly{};
      VkPipelineViewportStateCreateInfo viewport{};
      VkPipelineRasterizationStateCreateInfo raster{};
      VkPipelineMultisampleStateCreateInfo samples{};
      std::vector<VkSampleMask> masks;
      VkPipelineDepthStencilStateCreateInfo depth{};
      VkPipelineColorBlendStateCreateInfo blend{};
      std::vector<VkPipelineColorBlendAttachmentState> attachments;
      VkPipelineDynamicStateCreateInfo dynamic{};
      std::vector<VkDynamicState> states;
      explicit Graphics(const VkGraphicsPipelineCreateInfo &s) : info(s) {
        require(!s.pNext && !s.pTessellationState && !s.basePipelineHandle &&
                !(s.flags & VK_PIPELINE_CREATE_DERIVATIVE_BIT));
        for (uint32_t i = 0; i < s.stageCount; ++i)
          stages.emplace_back(s.pStages[i]);
        require(s.pVertexInputState && s.pInputAssemblyState && s.pViewportState && s.pRasterizationState &&
                s.pMultisampleState && s.pDepthStencilState && s.pColorBlendState && s.pDynamicState);
        vertex = *s.pVertexInputState;
        assembly = *s.pInputAssemblyState;
        viewport = *s.pViewportState;
        raster = *s.pRasterizationState;
        samples = *s.pMultisampleState;
        depth = *s.pDepthStencilState;
        blend = *s.pColorBlendState;
        dynamic = *s.pDynamicState;
        require(!vertex.pNext && !assembly.pNext && !viewport.pNext && !raster.pNext && !samples.pNext &&
                !depth.pNext && !blend.pNext && !dynamic.pNext);
        if (vertex.vertexBindingDescriptionCount)
          bindings.assign(vertex.pVertexBindingDescriptions,
                          vertex.pVertexBindingDescriptions + vertex.vertexBindingDescriptionCount);
        if (vertex.vertexAttributeDescriptionCount)
          attributes.assign(vertex.pVertexAttributeDescriptions,
                            vertex.pVertexAttributeDescriptions + vertex.vertexAttributeDescriptionCount);
        if (blend.attachmentCount)
          attachments.assign(blend.pAttachments, blend.pAttachments + blend.attachmentCount);
        if (dynamic.dynamicStateCount)
          states.assign(dynamic.pDynamicStates, dynamic.pDynamicStates + dynamic.dynamicStateCount);
        require(std::find(states.begin(), states.end(), VK_DYNAMIC_STATE_VIEWPORT) != states.end() &&
                std::find(states.begin(), states.end(), VK_DYNAMIC_STATE_SCISSOR) != states.end());
        if (samples.pSampleMask)
          masks.assign(samples.pSampleMask, samples.pSampleMask + (uint32_t(samples.rasterizationSamples) + 31) / 32);
      }
      void bind() {
        for (auto &stage : stages)
          boundStages.push_back(stage.bind());
        vertex.pVertexBindingDescriptions = bindings.data();
        vertex.pVertexAttributeDescriptions = attributes.data();
        viewport.pViewports = nullptr;
        viewport.pScissors = nullptr;
        samples.pSampleMask = masks.empty() ? nullptr : masks.data();
        blend.pAttachments = attachments.data();
        dynamic.pDynamicStates = states.data();
        info.pStages = boundStages.data();
        info.pVertexInputState = &vertex;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pDepthStencilState = &depth;
        info.pColorBlendState = &blend;
        info.pDynamicState = &dynamic;
      }
    };
  } // namespace
  struct Service::Impl {
    VkDevice device;
    // REMIX_PIPELINE_STATISTICS (VK_KHR_pipeline_executable_properties):
    // Compiles capture the driver's statistics for the report.
    bool statistics = false;
    PFN_vkGetPipelineExecutablePropertiesKHR executableProperties{};
    PFN_vkGetPipelineExecutableStatisticsKHR executableStatistics{};
    // "name value" pairs of each executable's statistics, executables separated by " | ".
    std::string describe(VkPipeline handle) const noexcept try {
      std::string text;
      VkPipelineInfoKHR info{.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = handle};
      uint32_t count = 0;
      if (!executableProperties || executableProperties(device, &info, &count, nullptr) != VK_SUCCESS)
        return text;
      for (uint32_t n = 0; n < count; ++n) {
        VkPipelineExecutableInfoKHR executable{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = handle, .executableIndex = n};
        uint32_t entries = 0;
        if (executableStatistics(device, &executable, &entries, nullptr) != VK_SUCCESS)
          continue;
        std::vector<VkPipelineExecutableStatisticKHR> values(
            entries, {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
        if (executableStatistics(device, &executable, &entries, values.data()) != VK_SUCCESS)
          continue;
        if (!text.empty())
          text += " |";
        for (const auto &v : values) {
          text += std::string(" ") + v.name + "=";
          switch (v.format) {
          case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
            text += v.value.b32 ? "1" : "0";
            break;
          case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
            text += std::to_string(v.value.i64);
            break;
          case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
            text += std::to_string(v.value.u64);
            break;
          default:
            text += std::to_string(v.value.f64);
            break;
          }
        }
      }
      return text;
    } catch (...) {
      return {};
    }
    VkPipelineCache cache{};
    CacheIdentity identity;
    std::filesystem::path path;
    mutable std::mutex mutex;
    Statistics stats;
    // Immutable objects are retained until the compiler and GPU have stopped.
    struct Object {
      uint64_t handle;
      std::function<void()> destroy;
      uint32_t type = 0;
    };
    std::map<std::string, Object> objects;
    std::map<std::pair<uint32_t, uint64_t>, std::string> definitions;
    uint64_t interned = 0; // long definitions named by number (intern)
    // Shader modules are counted, not retained: one reference a create call,
    // one a pipeline still to compile, and the module is destroyed with the
    // last. The driver keeps a copy of a module's code for as long as it
    // exists (99 of them in a Garry's Mod session), and a key holding the
    // code was another. A module is known by a hash of its code, and keeps
    // its number when it is created again, so the pipelines made from it are
    // found again.
    struct ModuleKey {
      uint64_t first = 0, second = 0, bytes = 0;
      uint32_t flags = 0;
      auto operator<=>(const ModuleKey &) const = default;
    };
    struct Module {
      VkShaderModule handle{};
      uint32_t references = 0;
      bool raySubgroups = false;
    };
    uint32_t raySubgroupSize = 0; // Service's
    std::map<ModuleKey, uint64_t> moduleNumbers;
    std::map<ModuleKey, Module> modules;
    std::map<uint64_t, ModuleKey> moduleKeys; // by handle
    // The keys of permanent code (nameCode), which neither moves nor changes:
    // hashing takes about 0.6 ms a megabyte, and a scene that wants other
    // lighting variants asks for some 25 modules of nearly one in a frame.
    std::map<std::pair<const uint32_t *, size_t>, ModuleKey> permanentKeys; // guarded by mutex
    std::mutex releaseMutex;
    static inline thread_local bool enqueuing = false; // this thread is inside enqueue's locked part
    std::vector<uint64_t> released;                    // holds dropped while the mutex was taken (releaseMutex)
    static ModuleKey moduleKey(const VkShaderModuleCreateInfo &info) {
      const auto mix = [](uint64_t h) {
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ull;
        return h ^ (h >> 33);
      };
      ModuleKey key{0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, info.codeSize, uint32_t(info.flags)};
      const size_t words = info.codeSize / sizeof(uint32_t);
      for (size_t i = 0; i < words; ++i) {
        const uint64_t word = info.pCode[i];
        key.first = (key.first ^ word) * 0x100000001b3ull;
        key.second = mix(key.second + word + i);
      }
      key.first = mix(key.first);
      return key;
    }
    // Caller holds mutex.
    void releaseModule(uint64_t handle) {
      const auto key = moduleKeys.find(handle);
      if (key == moduleKeys.end())
        return;
      const auto module = modules.find(key->second);
      if (module->second.references > 1) {
        --module->second.references;
        return;
      }
      vkDestroyShaderModule(device, module->second.handle, nullptr);
      definitions.erase({uint32_t(VK_OBJECT_TYPE_SHADER_MODULE), handle});
      moduleNames.erase(handle);
      modules.erase(module);
      moduleKeys.erase(key);
    }
    void releaseDeferred() { // caller holds mutex
      std::vector<uint64_t> handles;
      {
        std::lock_guard lock(releaseMutex);
        handles.swap(released);
      }
      for (const uint64_t handle : handles)
        releaseModule(handle);
    }
    // A reference for a pipeline's compile, dropped with the recipe. Caller
    // holds mutex; the drop may come on any thread.
    std::shared_ptr<void> holdModule(VkShaderModule module) {
      const auto key = moduleKeys.find(uint64_t(module));
      if (key == moduleKeys.end())
        return {};
      ++modules.at(key->second).references;
      return std::shared_ptr<void>(nullptr, [this, handle = uint64_t(module)](void *) {
        // The queue drops a compile it will not run while enqueue holds the
        // mutex on this thread: released at the next call instead.
        if (enqueuing) {
          std::lock_guard lock(releaseMutex);
          released.push_back(handle);
        } else {
          std::lock_guard lock(mutex);
          releaseModule(handle);
        }
      });
    }
    std::map<VkRenderPass, std::string> compatiblePasses;
    struct Pipeline {
      VkPipeline handle{};
      PreparationQueue::Ticket job;
      // Set once the handle is created: the job then still saves the cache
      // (about 150 ms for 100 MiB), which a frame does not wait for.
      std::atomic<bool> compiled{false};
    };
    std::map<std::string, std::shared_ptr<Pipeline>> pipelines;
    // Dev report (guarded by mutex): compiles and saves, milliseconds since
    // the service started.
    const std::chrono::steady_clock::time_point born = std::chrono::steady_clock::now();
    std::map<uint64_t, std::string> moduleNames;
    struct Record {
      double queued = 0, started = 0, finished = 0;
      bool hit = false, failed = false;
      std::string name, statistics;
    };
    std::vector<Record> records;
    std::vector<std::pair<double, std::string>> events;
    double since() const {
      return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - born).count();
    }
    // A stage's module name and its non-zero specialization constants.
    std::string stageName(const Stage &stage) {
      auto name = moduleNames.count(uint64_t(stage.info.module)) ? moduleNames[uint64_t(stage.info.module)]
                                                                 : std::string("module");
      std::string constants;
      for (const auto &entry : stage.entries) {
        uint64_t value = 0;
        std::memcpy(&value, stage.data.data() + entry.offset, std::min<size_t>(entry.size, sizeof(value)));
        if (value)
          constants += (constants.empty() ? "" : ",") + std::to_string(entry.constantID) +
                       (value == 1 ? "" : "=" + std::to_string(value));
      }
      return constants.empty() ? name : name + "[" + constants + "]";
    }
    // Cache writes are coalesced: a save covers every compile finished before it.
    std::mutex saveMutex;
    std::atomic<uint64_t> saveRequests{0};
    std::atomic<bool> saveQueued{false};
    uint64_t savedRequest = 0; // guarded by saveMutex
    bool staleRemoved = false; // guarded by saveMutex
    PreparationQueue queue;
    explicit Impl(VkDevice value) : device(value), queue(compilerThreads()) {}
    // Independent pipelines compile concurrently; drivers compile each one on
    // the calling thread. REMIX_PIPELINE_THREADS overrides the worker count.
    static unsigned compilerThreads() {
      if (const char *value = std::getenv("REMIX_PIPELINE_THREADS"); value && *value)
        return std::clamp(unsigned(std::strtoul(value, nullptr, 10)), 1u, 64u);
      return std::clamp(std::thread::hardware_concurrency() / 2, 1u, 16u);
    }
    std::string definition(uint32_t type, uint64_t handle) {
      // Caller holds mutex. An object used after its release is the caller's
      // error: refused, as an invalid one is.
      const auto found = definitions.find({type, handle});
      if (found == definitions.end())
        throw VK_ERROR_FEATURE_NOT_PRESENT;
      return found->second;
    }
    template <class Handle, class Create, class Destroy, class Info>
    VkResult intern(uint32_t type, Key key, const Info *info, Handle *out, Create create, Destroy destroy) {
      std::lock_guard lock(mutex);
      key.add(type);
      if (auto found = objects.find(key.bytes); found != objects.end()) {
        *out = Handle(found->second.handle);
        return VK_SUCCESS;
      }
      auto result = create(device, info, nullptr, out);
      if (result != VK_SUCCESS)
        return result;
      const auto value = *out;
      try {
        // What other keys name this object by. A long definition (a shader
        // module's is its code, megabytes of it) is named by its number
        // instead: equal definitions are one object here, so the number says
        // as much, and every pipeline's key (kept twice, here and by the
        // queue) no longer holds a copy of its module (600 MiB of them in a
        // session, each module 7 to 17 times).
        std::string name = key.bytes;
        if (name.size() > 1024) {
          const uint64_t serial = ++interned;
          name.assign("interned object ");
          name.append(reinterpret_cast<const char *>(&serial), sizeof(serial));
          name.append(reinterpret_cast<const char *>(&type), sizeof(type));
        }
        definitions.emplace(std::make_pair(type, uint64_t(value)), std::move(name));
        objects.emplace(std::move(key.bytes),
                        Object{uint64_t(value), [=, this] { destroy(device, value, nullptr); }, type});
      } catch (...) {
        definitions.erase({type, uint64_t(value)});
        destroy(device, value, nullptr);
        *out = {};
        throw;
      }
      return VK_SUCCESS;
    }
    void stageKey(Key &key, const Stage &stage) {
      key.add(stage.info.flags);
      key.add(stage.info.stage);
      key.add(definition(VK_OBJECT_TYPE_SHADER_MODULE, uint64_t(stage.info.module)));
      if (!stage.hold)
        stage.hold = holdModule(stage.info.module);
      key.add(stage.name);
      key.add(stage.hasSubgroup);
      if (stage.hasSubgroup)
        key.add(stage.subgroup.requiredSubgroupSize);
      auto entries = stage.entries;
      std::sort(entries.begin(), entries.end(), [](auto a, auto b) { return a.constantID < b.constantID; });
      key.add(uint32_t(entries.size()));
      for (auto entry : entries) {
        key.add(entry.constantID);
        key.blob(stage.data.data() + entry.offset, entry.size);
      }
    }
    // Schedules a compile (or finds the existing one) without waiting, so a
    // batch of pipelines is queued before any of it is awaited.
    std::shared_ptr<Pipeline>
    enqueue(std::string key, std::string name,
            std::function<VkResult(VkPipeline *, VkPipelineCreationFeedbackCreateInfo *)> compile,
            PreparationQueue::Kind kind = PreparationQueue::Kind::Parallel) {
      queue.checkCancelled();
      std::shared_ptr<Pipeline> result;
      {
        std::lock_guard lock(mutex);
        releaseDeferred();
        struct Enqueuing {
          Enqueuing() { enqueuing = true; }
          ~Enqueuing() { enqueuing = false; }
        } inside;
        auto found = pipelines.find(key);
        if (found != pipelines.end()) {
          result = found->second;
          if (result->compiled)
            ++stats.reused;
          else
            ++stats.deduplicated;
          // Wanted now: a prewarmed compile joins the ordinary ones.
          if (kind != PreparationQueue::Kind::Background)
            queue.promote(result->job);
        } else {
          result = std::make_shared<Pipeline>();
          ++stats.requested;
          const size_t record = records.size();
          records.push_back({.queued = since(), .name = std::move(name)});
          result->job = queue.request(
              key,
              [this, result, record, compile = std::move(compile)] {
                const auto start = std::chrono::steady_clock::now();
                {
                  std::lock_guard lock(mutex);
                  records[record].started = since();
                }
                bool hit = false;
                VkPipelineCreationFeedback feedback{};
                VkPipelineCreationFeedbackCreateInfo info{.sType =
                                                              VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                          .pPipelineCreationFeedback = &feedback};
                const auto status = compile(&result->handle, stats.feedback ? &info : nullptr);
                const auto elapsed = std::chrono::steady_clock::now() - start;
                auto description = status == VK_SUCCESS && statistics ? describe(result->handle) : std::string{};
                {
                  std::lock_guard lock(mutex);
                  ++stats.completed;
                  stats.milliseconds += std::chrono::duration<double, std::milli>(elapsed).count();
                  // With the count, so a caller that sees it completed can use it.
                  if (status == VK_SUCCESS) {
                    ++stats.created;
                    result->compiled = true;
                  } else
                    ++stats.failed;
                  auto &entry = records[record];
                  entry.finished = since();
                  entry.failed = status != VK_SUCCESS;
                  entry.statistics = std::move(description);
                  if (feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) {
                    stats.driverNanoseconds += feedback.duration;
                    entry.hit = feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
                    stats.cacheHits += entry.hit;
                    hit = entry.hit;
                  }
                }
                if (status != VK_SUCCESS) {
                  if (result->handle)
                    vkDestroyPipeline(device, result->handle, nullptr);
                  result->handle = {};
                  throw status;
                }
                // A cache hit added nothing to save.
                if (!hit)
                  scheduleSave();
              },
              kind);
          pipelines.emplace(std::move(key), result);
        }
      }
      return result;
    }
    // Workers compile a missing pipeline inline or wait for another worker's
    // compile of it; other threads get VK_NOT_READY until it is ready.
    VkResult resolve(const std::shared_ptr<Pipeline> &result, VkPipeline *out) {
      *out = {};
      if (queue.onWorker())
        queue.finishOnWorker(result->job);
      if (result->compiled) {
        *out = result->handle;
        return VK_SUCCESS;
      }
      if (!result->job->ready())
        return VK_NOT_READY;
      try {
        result->job->check();
      } catch (VkResult error) {
        return error;
      }
      *out = result->handle;
      return VK_SUCCESS;
    }
    // Its own background job, so a pipeline's waiter never waits for the file
    // and active compiles never lose a worker to cache serialization.
    void scheduleSave() {
      if (!cache)
        return;
      const uint64_t request = ++saveRequests;
      if (saveQueued.exchange(true))
        return;
      queue.request(
          "pipeline cache save " + std::to_string(request),
          [this, request] {
            saveQueued.store(false);
            save(request);
          },
          PreparationQueue::Kind::Background);
    }
    void save() noexcept {
      if (cache)
        save(++saveRequests);
    }
    void save(uint64_t request) noexcept {
      std::lock_guard saving(saveMutex);
      if (savedRequest >= request)
        return; // A later save already included this compile.
      savedRequest = saveRequests.load();
      const double started = since();
      try {
        size_t size = 0;
        if (vkGetPipelineCacheData(device, cache, &size, nullptr) != VK_SUCCESS)
          return;
        if (size > maxCacheBytes) {
          // Saving stops here for good, since the cache never shrinks; without
          // the file the next run starts a cache of only what it compiles.
          std::error_code ignored;
          const bool removed = std::filesystem::remove(path, ignored);
          std::lock_guard lock(mutex);
          if (removed) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "cache of %.1f MiB is over the limit; removed it so "
                          "the next run starts a new one",
                          size / 1048576.0);
            events.emplace_back(started, line);
          }
          return;
        }
        std::vector<uint8_t> bytes(size);
        if (vkGetPipelineCacheData(device, cache, &size, bytes.data()) != VK_SUCCESS)
          return;
        bytes.resize(size);
        const bool ok = writeCache(path, identity, bytes);
        if (ok && !staleRemoved) {
          staleRemoved = true;
          removeStaleCaches(path);
        }
        std::lock_guard lock(mutex);
        stats.cacheWriteFailed = !ok;
        char line[160];
        std::snprintf(line, sizeof(line), "cache save of %.1f MiB took %.0f ms%s", size / 1048576.0, since() - started,
                      ok ? "" : " (write failed)");
        events.emplace_back(started, line);
      } catch (...) {
        std::lock_guard lock(mutex);
        stats.cacheWriteFailed = true;
      }
    }
  };
  Service::Service(VkDevice device, const VkPhysicalDeviceProperties &p, bool feedback, bool statistics,
                   uint32_t raySubgroupSize)
      : impl(std::make_unique<Impl>(device)) {
    auto &g = *impl;
    g.raySubgroupSize = raySubgroupSize;
    g.stats.feedback = feedback;
    if (statistics) {
      g.executableProperties = reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(
          vkGetDeviceProcAddr(device, "vkGetPipelineExecutablePropertiesKHR"));
      g.executableStatistics = reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(
          vkGetDeviceProcAddr(device, "vkGetPipelineExecutableStatisticsKHR"));
      g.statistics = g.executableProperties && g.executableStatistics;
    }
    g.identity = {p.vendorID, p.deviceID, p.driverVersion};
    std::copy_n(p.pipelineCacheUUID, 16, g.identity.uuid.begin());
    std::error_code directoryError;
    const auto workingDirectory = std::filesystem::current_path(directoryError);
    const char *directory = std::getenv("REMIX_CONFIG_DIR");
    const auto configDirectory = directory && *directory
                                     ? utf8Path(directory)
                                     : (directoryError ? std::filesystem::path(".") : workingDirectory) / "openremix";
    g.path = configDirectory / "cache" / "vulkan" /
             (std::to_string(p.vendorID) + "-" + std::to_string(p.deviceID) + "-" + std::to_string(p.driverVersion) +
              ".bin");
    auto data = readCache(g.path, g.identity);
    VkPipelineCacheCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                 .initialDataSize = data.size(),
                                 .pInitialData = data.data()};
    auto status = vkCreatePipelineCache(device, &ci, nullptr, &g.cache);
    g.stats.cacheLoaded = status == VK_SUCCESS && !data.empty();
    if (status != VK_SUCCESS) {
      ci.initialDataSize = 0;
      ci.pInitialData = nullptr;
      vkCreatePipelineCache(device, &ci, nullptr, &g.cache);
    }
    std::lock_guard lock(registryMutex);
    registry.emplace(device, &g);
  }
  Service::~Service() {
    stop();
    auto &g = *impl;
    g.save();
    for (auto &[key, p] : g.pipelines)
      if (p->handle)
        vkDestroyPipeline(g.device, p->handle, nullptr);
    {
      // Modules still referenced (a caller that kept one, a compile never run).
      std::lock_guard lock(g.mutex);
      for (auto &[key, module] : g.modules)
        vkDestroyShaderModule(g.device, module.handle, nullptr);
      g.modules.clear();
      g.moduleKeys.clear();
    }
    // Layouts referencing immutable samplers are destroyed before the samplers.
    for (auto type : {VK_OBJECT_TYPE_PIPELINE_LAYOUT, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
                      VK_OBJECT_TYPE_SHADER_MODULE, VK_OBJECT_TYPE_RENDER_PASS, VK_OBJECT_TYPE_SAMPLER})
      for (auto &[key, object] : g.objects)
        if (object.type == uint32_t(type))
          object.destroy();
    if (g.cache)
      vkDestroyPipelineCache(g.device, g.cache, nullptr);
    std::lock_guard lock(registryMutex);
    registry.erase(g.device);
  }
  void Service::stop() { impl->queue.stop(); }
  void Service::cancel(const PreparationQueue::Ticket &job) { impl->queue.cancel(job); }
  PreparationQueue::Ticket Service::prepare(const std::string &key, std::function<void()> work) {
    return impl->queue.request("configuration:" + key, std::move(work));
  }
  Statistics Service::statistics() const {
    std::lock_guard lock(impl->mutex);
    return impl->stats;
  }
  void Service::note(const std::string &event) {
    std::lock_guard lock(impl->mutex);
    impl->events.emplace_back(impl->since(), event);
  }
  std::string Service::report() const {
    auto &g = *impl;
    std::lock_guard lock(g.mutex);
    const auto &s = g.stats;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "# pipelines requested %llu, created %llu, failed %llu, reused "
                  "%llu, deduplicated %llu, cache hits %llu; compile time %.0f ms "
                  "summed over %u workers; cache %s\n",
                  (unsigned long long)s.requested, (unsigned long long)s.created, (unsigned long long)s.failed,
                  (unsigned long long)s.reused, (unsigned long long)s.deduplicated, (unsigned long long)s.cacheHits,
                  s.milliseconds, Impl::compilerThreads(), s.cacheLoaded ? "loaded" : "not loaded");
    std::string text = line;
    text += "# queued started finished compile(ms) hit name, and events "
            "(milliseconds since the service started)\n";
    // Compiles and events merged in time order.
    std::vector<std::pair<double, std::string>> lines = g.events;
    for (const auto &r : g.records) {
      if (r.finished)
        std::snprintf(line, sizeof(line), "%9.0f %9.0f %9.0f %8.0f %s %s%s", r.queued, r.started, r.finished,
                      r.finished - r.started, r.hit ? "hit " : "miss", r.name.c_str(), r.failed ? " FAILED" : "");
      else
        std::snprintf(line, sizeof(line), "%9.0f %9s %9s %8s %s %s", r.queued, r.started ? "running" : "queued", "", "",
                      "    ", r.name.c_str());
      lines.emplace_back(r.queued, std::string(line) + (r.statistics.empty() ? "" : " #" + r.statistics));
    }
    std::stable_sort(lines.begin(), lines.end(), [](auto &a, auto &b) { return a.first < b.first; });
    for (const auto &[time, entry] : lines) {
      if (entry.empty() || entry[0] != ' ') {
        std::snprintf(line, sizeof(line), "%9.0f # ", time);
        text += line;
      }
      text += entry + "\n";
    }
    return text;
  }
  void nameCode(const void *code, const char *name, bool permanent) {
    std::lock_guard lock(nameMutex);
    codeNames[code] = name;
    if (permanent)
      permanentCode.insert(code);
  }

  VKAPI_ATTR VkResult VKAPI_CALL createShaderModule(VkDevice d, const VkShaderModuleCreateInfo *i,
                                                    const VkAllocationCallbacks *a, VkShaderModule *out) {
    require(!a && !i->pNext && i->codeSize % sizeof(uint32_t) == 0);
    auto &g = service(d);
    const bool keep = !i->flags && permanent(i->pCode);
    std::optional<Service::Impl::ModuleKey> known;
    if (keep) {
      std::lock_guard lock(g.mutex);
      if (const auto found = g.permanentKeys.find({i->pCode, i->codeSize}); found != g.permanentKeys.end())
        known = found->second;
    }
    const auto key = known ? *known : Service::Impl::moduleKey(*i);
    auto name = codeName(i->pCode, i->codeSize);
    std::lock_guard lock(g.mutex);
    if (keep && !known)
      g.permanentKeys.emplace(std::make_pair(i->pCode, i->codeSize), key);
    g.releaseDeferred();
    if (const auto found = g.modules.find(key); found != g.modules.end()) {
      ++found->second.references;
      *out = found->second.handle;
      return VK_SUCCESS;
    }
    const auto result = vkCreateShaderModule(d, i, nullptr, out);
    if (result != VK_SUCCESS)
      return result;
    auto &number = g.moduleNumbers[key];
    if (!number)
      number = ++g.interned;
    std::string definition("shader module ");
    definition.append(reinterpret_cast<const char *>(&number), sizeof(number));
    g.modules[key] = {*out, 1, raySubgroups(i->pCode, i->codeSize / sizeof(uint32_t))};
    g.moduleKeys[uint64_t(*out)] = key;
    g.definitions[{uint32_t(VK_OBJECT_TYPE_SHADER_MODULE), uint64_t(*out)}] = std::move(definition);
    g.moduleNames[uint64_t(*out)] = std::move(name);
    return VK_SUCCESS;
  }
  VKAPI_ATTR void VKAPI_CALL destroyShaderModule(VkDevice d, VkShaderModule module, const VkAllocationCallbacks *) {
    if (!module)
      return;
    auto &g = service(d);
    std::lock_guard lock(g.mutex);
    g.releaseDeferred();
    g.releaseModule(uint64_t(module));
  }
  VKAPI_ATTR VkResult VKAPI_CALL createSampler(VkDevice d, const VkSamplerCreateInfo *i, const VkAllocationCallbacks *a,
                                               VkSampler *out) {
    require(!a && !i->pNext);
    Key k;
    k.add(i->flags);
    k.add(i->magFilter);
    k.add(i->minFilter);
    k.add(i->mipmapMode);
    k.add(i->addressModeU);
    k.add(i->addressModeV);
    k.add(i->addressModeW);
    k.add(i->mipLodBias);
    k.add(i->anisotropyEnable);
    k.add(i->maxAnisotropy);
    k.add(i->compareEnable);
    k.add(i->compareOp);
    k.add(i->minLod);
    k.add(i->maxLod);
    k.add(i->borderColor);
    k.add(i->unnormalizedCoordinates);
    return service(d).intern(VK_OBJECT_TYPE_SAMPLER, std::move(k), i, out, vkCreateSampler, vkDestroySampler);
  }
  VKAPI_ATTR VkResult VKAPI_CALL createDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *i,
                                                           const VkAllocationCallbacks *a, VkDescriptorSetLayout *out) {
    require(!a && !i->pNext);
    auto &g = service(d);
    Key k;
    k.add(i->flags);
    k.add(i->bindingCount);
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    if (i->bindingCount)
      bindings.assign(i->pBindings, i->pBindings + i->bindingCount);
    std::sort(bindings.begin(), bindings.end(), [](auto a, auto b) { return a.binding < b.binding; });
    {
      std::lock_guard lock(g.mutex);
      for (const auto &b : bindings) {
        k.add(b.binding);
        k.add(b.descriptorType);
        k.add(b.descriptorCount);
        k.add(b.stageFlags);
        k.add(bool(b.pImmutableSamplers));
        if (b.pImmutableSamplers)
          for (uint32_t n = 0; n < b.descriptorCount; ++n)
            k.add(g.definition(VK_OBJECT_TYPE_SAMPLER, uint64_t(b.pImmutableSamplers[n])));
      }
    }
    return g.intern(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, std::move(k), i, out, vkCreateDescriptorSetLayout,
                    vkDestroyDescriptorSetLayout);
  }
  VKAPI_ATTR VkResult VKAPI_CALL createPipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *i,
                                                      const VkAllocationCallbacks *a, VkPipelineLayout *out) {
    require(!a && !i->pNext);
    auto &g = service(d);
    Key k;
    k.add(i->flags);
    k.add(i->setLayoutCount);
    {
      std::lock_guard lock(g.mutex);
      for (uint32_t n = 0; n < i->setLayoutCount; ++n)
        k.add(g.definition(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, uint64_t(i->pSetLayouts[n])));
    }
    k.add(i->pushConstantRangeCount);
    for (uint32_t n = 0; n < i->pushConstantRangeCount; ++n) {
      const auto &r = i->pPushConstantRanges[n];
      k.add(r.stageFlags);
      k.add(r.offset);
      k.add(r.size);
    }
    return g.intern(VK_OBJECT_TYPE_PIPELINE_LAYOUT, std::move(k), i, out, vkCreatePipelineLayout,
                    vkDestroyPipelineLayout);
  }
  VKAPI_ATTR VkResult VKAPI_CALL createRenderPass(VkDevice d, const VkRenderPassCreateInfo *i,
                                                  const VkAllocationCallbacks *a, VkRenderPass *out) {
    require(!a && !i->pNext);
    Key k;
    k.add(i->flags);
    k.add(i->attachmentCount);
    for (uint32_t n = 0; n < i->attachmentCount; ++n) {
      const auto &r = i->pAttachments[n];
      k.add(r.flags);
      k.add(r.format);
      k.add(r.samples);
      k.add(r.loadOp);
      k.add(r.storeOp);
      k.add(r.stencilLoadOp);
      k.add(r.stencilStoreOp);
      k.add(r.initialLayout);
      k.add(r.finalLayout);
    }
    k.add(i->subpassCount);
    auto references = [&](const VkAttachmentReference *p, uint32_t count) {
      k.add(bool(p));
      if (p)
        for (uint32_t n = 0; n < count; ++n) {
          k.add(p[n].attachment);
          k.add(p[n].layout);
        }
    };
    for (uint32_t n = 0; n < i->subpassCount; ++n) {
      const auto &r = i->pSubpasses[n];
      k.add(r.flags);
      k.add(r.pipelineBindPoint);
      k.add(r.inputAttachmentCount);
      k.add(r.colorAttachmentCount);
      references(r.pInputAttachments, r.inputAttachmentCount);
      references(r.pColorAttachments, r.colorAttachmentCount);
      references(r.pResolveAttachments, r.colorAttachmentCount);
      references(r.pDepthStencilAttachment, 1);
      k.add(r.preserveAttachmentCount);
      for (uint32_t j = 0; j < r.preserveAttachmentCount; ++j)
        k.add(r.pPreserveAttachments[j]);
    }
    k.add(i->dependencyCount);
    for (uint32_t n = 0; n < i->dependencyCount; ++n) {
      const auto &r = i->pDependencies[n];
      k.add(r.srcSubpass);
      k.add(r.dstSubpass);
      k.add(r.srcStageMask);
      k.add(r.dstStageMask);
      k.add(r.srcAccessMask);
      k.add(r.dstAccessMask);
      k.add(r.dependencyFlags);
    }
    auto &g = service(d);
    const auto result =
        g.intern(VK_OBJECT_TYPE_RENDER_PASS, std::move(k), i, out, vkCreateRenderPass, vkDestroyRenderPass);
    if (result != VK_SUCCESS)
      return result;
    // Vulkan compatibility excludes load/store ops, image layouts, dependencies
    // and preserve attachments. Capture formats/samples at each referenced slot.
    Key compatible;
    compatible.add(i->flags);
    compatible.add(i->subpassCount);
    auto reference = [&](const VkAttachmentReference *r) {
      const bool used = r && r->attachment != VK_ATTACHMENT_UNUSED;
      compatible.add(used);
      if (used) {
        require(r->attachment < i->attachmentCount);
        compatible.add(i->pAttachments[r->attachment].format);
        compatible.add(i->pAttachments[r->attachment].samples);
      }
    };
    for (uint32_t n = 0; n < i->subpassCount; ++n) {
      const auto &s = i->pSubpasses[n];
      compatible.add(s.flags);
      compatible.add(s.pipelineBindPoint);
      compatible.add(s.inputAttachmentCount);
      compatible.add(s.colorAttachmentCount);
      for (uint32_t j = 0; j < s.inputAttachmentCount; ++j)
        reference(s.pInputAttachments + j);
      for (uint32_t j = 0; j < s.colorAttachmentCount; ++j) {
        reference(s.pColorAttachments + j);
        if (i->subpassCount > 1)
          reference(s.pResolveAttachments ? s.pResolveAttachments + j : nullptr);
      }
      reference(s.pDepthStencilAttachment);
    }
    std::lock_guard lock(g.mutex);
    g.compatiblePasses[*out] = std::move(compatible.bytes);
    return result;
  }
#define RETAIN(Name, Handle)                                                                                           \
  VKAPI_ATTR void VKAPI_CALL destroy##Name(VkDevice, Handle, const VkAllocationCallbacks *) {}
  RETAIN(Sampler, VkSampler)
  RETAIN(DescriptorSetLayout, VkDescriptorSetLayout)
  RETAIN(PipelineLayout, VkPipelineLayout)
  RETAIN(RenderPass, VkRenderPass)
  RETAIN(Pipeline, VkPipeline)
#undef RETAIN
  namespace {
    // Every pipeline of a call is queued before any is awaited: workers compile
    // the rest of the batch while the caller compiles or waits for one of them.
    VkResult resolveBatch(Service::Impl &g, const std::vector<std::shared_ptr<Service::Impl::Pipeline>> &batch,
                          VkPipeline *out) {
      VkResult result = VK_SUCCESS;
      for (size_t n = 0; n < batch.size(); ++n)
        if (const auto r = g.resolve(batch[n], out + n); r != VK_SUCCESS)
          result = r;
      return result;
    }
  } // namespace
  namespace {
    std::shared_ptr<Service::Impl::Pipeline>
    enqueueCompute(Service::Impl &g, const VkComputePipelineCreateInfo &info,
                   PreparationQueue::Kind kind = PreparationQueue::Kind::Parallel) {
      auto recipe = std::make_shared<Compute>(info);
      Key k;
      k.add(uint32_t(VK_PIPELINE_BIND_POINT_COMPUTE));
      k.add(recipe->info.flags);
      {
        std::lock_guard lock(g.mutex);
        auto &stage = recipe->stage;
        if (const auto module = g.moduleKeys.find(uint64_t(stage.info.module));
            g.raySubgroupSize && !stage.hasSubgroup && module != g.moduleKeys.end() &&
            g.modules.at(module->second).raySubgroups) {
          stage.subgroup.requiredSubgroupSize = g.raySubgroupSize;
          stage.hasSubgroup = true;
        }
        g.stageKey(k, stage);
        k.add(g.definition(VK_OBJECT_TYPE_PIPELINE_LAYOUT, uint64_t(recipe->info.layout)));
      }
      std::string name;
      {
        std::lock_guard lock(g.mutex);
        name = g.stageName(recipe->stage);
      }
      return g.enqueue(
          std::move(k.bytes), std::move(name),
          [recipe, &g](VkPipeline *p, VkPipelineCreationFeedbackCreateInfo *feedback) {
            recipe->info.stage = recipe->stage.bind();
            recipe->info.pNext = feedback;
            if (g.statistics)
              recipe->info.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
            return vkCreateComputePipelines(g.device, g.cache, 1, &recipe->info, nullptr, p);
          },
          kind);
    }
  } // namespace
  VKAPI_ATTR VkResult VKAPI_CALL createComputePipelines(VkDevice d, VkPipelineCache, uint32_t count,
                                                        const VkComputePipelineCreateInfo *infos,
                                                        const VkAllocationCallbacks *a, VkPipeline *out) {
    require(!a);
    std::fill_n(out, count, VK_NULL_HANDLE);
    auto &g = service(d);
    std::vector<std::shared_ptr<Service::Impl::Pipeline>> batch;
    batch.reserve(count);
    for (uint32_t n = 0; n < count; ++n)
      batch.push_back(enqueueCompute(g, infos[n]));
    return resolveBatch(g, batch, out);
  }
  VKAPI_ATTR void VKAPI_CALL prefetchComputePipelines(VkDevice d, uint32_t count,
                                                      const VkComputePipelineCreateInfo *infos, bool background) {
    auto &g = service(d);
    for (uint32_t n = 0; n < count; ++n)
      enqueueCompute(g, infos[n], background ? PreparationQueue::Kind::Background : PreparationQueue::Kind::Parallel);
  }
  VKAPI_ATTR VkResult VKAPI_CALL createGraphicsPipelines(VkDevice d, VkPipelineCache, uint32_t count,
                                                         const VkGraphicsPipelineCreateInfo *infos,
                                                         const VkAllocationCallbacks *a, VkPipeline *out) {
    require(!a);
    std::fill_n(out, count, VK_NULL_HANDLE);
    auto &g = service(d);
    std::vector<std::shared_ptr<Service::Impl::Pipeline>> batch;
    batch.reserve(count);
    for (uint32_t n = 0; n < count; ++n) {
      auto r = std::make_shared<Graphics>(infos[n]);
      Key k;
      k.add(uint32_t(VK_PIPELINE_BIND_POINT_GRAPHICS));
      k.add(r->info.flags);
      k.add(r->info.stageCount);
      k.add(r->info.subpass);
      {
        std::lock_guard lock(g.mutex);
        for (const auto &s : r->stages)
          g.stageKey(k, s);
        k.add(g.definition(VK_OBJECT_TYPE_PIPELINE_LAYOUT, uint64_t(r->info.layout)));
        k.add(g.compatiblePasses.at(r->info.renderPass));
      }
      k.add(r->vertex.flags);
      k.add(r->vertex.vertexBindingDescriptionCount);
      k.add(r->vertex.vertexAttributeDescriptionCount);
      for (const auto &b : r->bindings) {
        k.add(b.binding);
        k.add(b.stride);
        k.add(b.inputRate);
      }
      for (const auto &a : r->attributes) {
        k.add(a.location);
        k.add(a.binding);
        k.add(a.format);
        k.add(a.offset);
      }
      k.add(r->assembly.flags);
      k.add(r->assembly.topology);
      k.add(r->assembly.primitiveRestartEnable);
      k.add(r->viewport.flags);
      k.add(r->viewport.viewportCount);
      k.add(r->viewport.scissorCount);
      k.add(r->raster.flags);
      k.add(r->raster.depthClampEnable);
      k.add(r->raster.rasterizerDiscardEnable);
      k.add(r->raster.polygonMode);
      k.add(r->raster.cullMode);
      k.add(r->raster.frontFace);
      k.add(r->raster.depthBiasEnable);
      k.add(r->raster.depthBiasConstantFactor);
      k.add(r->raster.depthBiasClamp);
      k.add(r->raster.depthBiasSlopeFactor);
      k.add(r->raster.lineWidth);
      k.add(r->samples.flags);
      k.add(r->samples.rasterizationSamples);
      k.add(r->samples.sampleShadingEnable);
      k.add(r->samples.minSampleShading);
      k.add(r->samples.alphaToCoverageEnable);
      k.add(r->samples.alphaToOneEnable);
      k.add(r->depth.flags);
      k.add(r->depth.depthTestEnable);
      k.add(r->depth.depthWriteEnable);
      k.add(r->depth.depthCompareOp);
      k.add(r->depth.depthBoundsTestEnable);
      k.add(r->depth.stencilTestEnable);
      k.add(r->depth.minDepthBounds);
      k.add(r->depth.maxDepthBounds);
      k.add(r->depth.front.failOp);
      k.add(r->depth.front.passOp);
      k.add(r->depth.front.depthFailOp);
      k.add(r->depth.front.compareOp);
      k.add(r->depth.front.compareMask);
      k.add(r->depth.front.writeMask);
      k.add(r->depth.front.reference);
      k.add(r->depth.back.failOp);
      k.add(r->depth.back.passOp);
      k.add(r->depth.back.depthFailOp);
      k.add(r->depth.back.compareOp);
      k.add(r->depth.back.compareMask);
      k.add(r->depth.back.writeMask);
      k.add(r->depth.back.reference);
      k.add(r->blend.flags);
      k.add(r->blend.logicOpEnable);
      k.add(r->blend.logicOp);
      k.add(r->blend.attachmentCount);
      k.add(r->dynamic.flags);
      k.add(r->dynamic.dynamicStateCount);
      k.add(uint32_t(r->masks.size()));
      for (auto m : r->masks)
        k.add(m);
      for (auto v : r->blend.blendConstants)
        k.add(v);
      for (auto v : r->states)
        k.add(v);
      for (const auto &b : r->attachments) {
        k.add(b.blendEnable);
        k.add(b.srcColorBlendFactor);
        k.add(b.dstColorBlendFactor);
        k.add(b.colorBlendOp);
        k.add(b.srcAlphaBlendFactor);
        k.add(b.dstAlphaBlendFactor);
        k.add(b.alphaBlendOp);
        k.add(b.colorWriteMask);
      }
      std::string name;
      {
        std::lock_guard lock(g.mutex);
        for (const auto &s : r->stages)
          name += (name.empty() ? "" : "+") + g.stageName(s);
      }
      batch.push_back(g.enqueue(std::move(k.bytes), std::move(name),
                                [r, &g](VkPipeline *p, VkPipelineCreationFeedbackCreateInfo *feedback) {
                                  r->bind();
                                  r->info.pNext = feedback;
                                  if (g.statistics)
                                    r->info.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
                                  return vkCreateGraphicsPipelines(g.device, g.cache, 1, &r->info, nullptr, p);
                                }));
    }
    return resolveBatch(g, batch, out);
  }
} // namespace remix::pipeline
