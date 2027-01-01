#include "postfx/remixfx_module.h"
#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>
#include <unordered_set>

namespace remix::postfx {
  namespace {
    using Descriptor = RemixFxDescriptor;
    // The few SPIR-V numbers read here (the SPIR-V specification, section 3).
    constexpr uint32_t magic = 0x07230203;
    enum Op : uint32_t {
      OpEntryPoint = 15,
      OpExecutionMode = 16,
      OpCapability = 17,
      OpTypeImage = 25,
      OpTypeSampler = 26,
      OpTypeSampledImage = 27,
      OpTypeArray = 28,
      OpTypeRuntimeArray = 29,
      OpTypeStruct = 30,
      OpTypePointer = 32,
      OpVariable = 59,
      OpDecorate = 71,
    };
    constexpr uint32_t executionModelCompute = 5, executionModeLocalSize = 17, decorationBinding = 33,
                       decorationDescriptorSet = 34, storageUniform = 2;

    // The descriptor behind a binding number that is not a user texture's.
    Descriptor sceneDescriptor(uint32_t binding) {
      using namespace remixfx;
      switch (binding) {
      case InputColor:
        return Descriptor::CombinedImageSampler;
      case OutputColor:
      case Exposure:
      case FocusState:
        return Descriptor::StorageImage;
      case SceneSampler:
      case SceneLinearSampler:
        return Descriptor::Sampler;
      case FrameValues:
      case ParameterValues:
        return Descriptor::UniformBuffer;
      case DistortionVolumes:
        return Descriptor::StorageBuffer;
      case LinearDepth:
      case Motion:
      case WorldNormal:
      case Albedo:
      case Roughness:
      case SurfaceFlags:
      case ObjectPicking:
      case ConeRadius:
      case BlueNoise:
      case ProjectedDepth:
        return Descriptor::SampledImage;
      default:
        return Descriptor::Unknown;
      }
    }
    // The Slang type, for user textures, which are always 2D.
    const char *shaderTypeName(Descriptor type) {
      switch (type) {
      case Descriptor::Sampler:
        return "SamplerState";
      case Descriptor::SampledImage:
        return "Texture2D";
      case Descriptor::CombinedImageSampler:
        return "Sampler2D";
      case Descriptor::StorageImage:
        return "RWTexture2D";
      case Descriptor::UniformBuffer:
        return "ConstantBuffer";
      case Descriptor::StorageBuffer:
        return "StructuredBuffer";
      default:
        return "an unrecognised type";
      }
    }
    const char *descriptorTypeName(Descriptor type) {
      switch (type) {
      case Descriptor::Sampler:
        return "a sampler";
      case Descriptor::SampledImage:
        return "a sampled image";
      case Descriptor::CombinedImageSampler:
        return "a combined image sampler";
      case Descriptor::StorageImage:
        return "a storage image";
      case Descriptor::UniformBuffer:
        return "a uniform buffer";
      case Descriptor::StorageBuffer:
        return "a storage buffer";
      default:
        return "an unrecognised type";
      }
    }
    bool listed(const std::vector<uint32_t> &list, uint32_t value) {
      return std::find(list.begin(), list.end(), value) != list.end();
    }
    bool endsWith(const std::string &value, const std::string &suffix) {
      return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
    }
  } // namespace

  bool reflectRemixFxModule(std::span<const uint32_t> code, RemixFxModule &module, std::string &error) {
    module = {};
    if (code.size() < 5 || code[0] != magic) {
      error = "the file is not a SPIR-V module";
      return false;
    }
    module.version = code[1];
    uint32_t entryPoints = 0;
    bool compute = false;
    std::unordered_map<uint32_t, uint32_t> sets, bindingOf, variableType, pointerTarget, pointerStorage, arrayElement,
        imageSampled;
    std::unordered_set<uint32_t> sampledImages, samplers, structs;
    // Decorations come before the types they decorate, so one walk indexes
    // everything and the variables are resolved after it.
    for (size_t at = 5; at < code.size();) {
      const uint32_t words = code[at] >> 16, op = code[at] & 0xffff;
      if (!words || words > code.size() - at) {
        error = "the SPIR-V module is cut off or damaged";
        return false;
      }
      const auto instruction = code.subspan(at, words);
      at += words;
      // Every instruction read below, by the operands it needs.
      const auto has = [&](uint32_t count) { return words > count; };
      switch (op) {
      case OpCapability:
        if (has(1))
          module.capabilities.push_back(instruction[1]);
        break;
      case OpEntryPoint:
        ++entryPoints;
        compute = has(3) && instruction[1] == executionModelCompute;
        for (size_t word = 3; word < instruction.size(); ++word) {
          bool ended = false;
          for (int byte = 0; byte < 4 && !ended; ++byte) {
            const char c = char(instruction[word] >> (8 * byte) & 0xff);
            if (!(ended = !c))
              module.entryPoint += c;
          }
          if (ended)
            break;
        }
        break;
      case OpExecutionMode:
        if (has(5) && instruction[2] == executionModeLocalSize)
          std::copy_n(instruction.begin() + 3, 3, module.localSize);
        break;
      case OpDecorate:
        if (has(3) && instruction[2] == decorationBinding) {
          module.bindings.push_back(instruction[3]);
          bindingOf[instruction[1]] = instruction[3];
        } else if (has(3) && instruction[2] == decorationDescriptorSet) {
          sets[instruction[1]] = instruction[3];
        }
        break;
      case OpVariable:
        if (has(3))
          variableType[instruction[2]] = instruction[1];
        break;
      case OpTypePointer:
        if (has(3)) {
          pointerStorage[instruction[1]] = instruction[2];
          pointerTarget[instruction[1]] = instruction[3];
        }
        break;
      case OpTypeArray:
      case OpTypeRuntimeArray:
        if (has(2))
          arrayElement[instruction[1]] = instruction[2];
        break;
      case OpTypeImage:
        if (has(7))
          imageSampled[instruction[1]] = instruction[7];
        break;
      case OpTypeSampledImage:
        if (has(1))
          sampledImages.insert(instruction[1]);
        break;
      case OpTypeSampler:
        if (has(1))
          samplers.insert(instruction[1]);
        break;
      case OpTypeStruct:
        if (has(1))
          structs.insert(instruction[1]);
        break;
      default:
        break;
      }
    }

    if (entryPoints != 1) {
      error = "expected exactly one entry point in the compiled module, found " + std::to_string(entryPoints);
      return false;
    }
    if (!compute) {
      error = "the entry point is not a compute shader";
      return false;
    }
    if (!module.localSize[0] || !module.localSize[1] || !module.localSize[2]) {
      error = "the entry point declares no [numthreads] workgroup size";
      return false;
    }
    for (const auto &[variable, set] : sets)
      if (set != 0) {
        error = "descriptor set " + std::to_string(set) + " is not bound by Remix; declare every resource in set 0";
        return false;
      }

    for (const auto &[variable, binding] : bindingOf) {
      const auto pointer = variableType.find(variable);
      const auto target = pointer != variableType.end() ? pointerTarget.find(pointer->second) : pointerTarget.end();
      if (target == pointerTarget.end())
        continue;
      const uint32_t type = target->second;
      // Each binding gets one descriptor here; an array would read past it.
      if (arrayElement.count(type)) {
        error = "binding " + std::to_string(binding) + " is an array of resources, which RemixFX does not bind";
        return false;
      }
      Descriptor found = Descriptor::Unknown;
      if (sampledImages.count(type))
        found = Descriptor::CombinedImageSampler;
      else if (const auto sampled = imageSampled.find(type); sampled != imageSampled.end())
        found = sampled->second == 2 ? Descriptor::StorageImage : Descriptor::SampledImage;
      else if (samplers.count(type))
        found = Descriptor::Sampler;
      else if (structs.count(type))
        found =
            pointerStorage[pointer->second] == storageUniform ? Descriptor::UniformBuffer : Descriptor::StorageBuffer;
      if (found != Descriptor::Unknown)
        module.types[binding] = found;
    }
    std::sort(module.bindings.begin(), module.bindings.end());
    module.bindings.erase(std::unique(module.bindings.begin(), module.bindings.end()), module.bindings.end());
    return true;
  }

  bool checkRemixFxPass(const RtxExternalEffectManifest &manifest, const RtxExternalEffectPass &pass,
                        const RemixFxModule &module, std::vector<RemixFxSlot> &slots, std::string &error) {
    using namespace remixfx;
    slots.clear();
    const auto name = [&](uint32_t index) {
      return index < manifest.textures.size() ? manifest.textures[index].id : std::to_string(index);
    };
    const auto fromFile = [&](uint32_t index) {
      return index < manifest.textures.size() && !manifest.textures[index].file.empty();
    };
    const bool writesOutput = listed(pass.writes, kRtxExternalEffectOutputTexture);

    // What the shader uses has to be declared. An undeclared binding would
    // silently read or store nothing.
    for (const uint32_t binding : module.bindings) {
      Descriptor type = Descriptor::Unknown;
      if (binding < UserRead) {
        type = sceneDescriptor(binding);
        if (binding == OutputColor && !writesOutput) {
          error = "the shader stores to OutputColor but the pass does not declare 'write output'";
          return false;
        }
      } else if (binding < UserWrite) {
        const uint32_t index = binding - UserRead;
        if (!listed(pass.reads, index)) {
          error = "the shader reads user texture binding " + std::to_string(binding) + " (" + name(index) +
                  ") but the pass does not declare 'read " + name(index) + "'";
          return false;
        }
        // A file texture brings its own address mode, so its sampler comes with it.
        type = fromFile(index) ? Descriptor::CombinedImageSampler : Descriptor::SampledImage;
      } else if (binding < BindingEnd) {
        const uint32_t index = binding - UserWrite;
        if (!listed(pass.writes, index)) {
          error = "the shader writes user texture binding " + std::to_string(binding) + " (" + name(index) +
                  ") but the pass does not declare 'write " + name(index) + "'";
          return false;
        }
        type = Descriptor::StorageImage;
      }
      if (type == Descriptor::Unknown) {
        error = "binding " + std::to_string(binding) + " is outside the RemixFX binding space";
        return false;
      }
      slots.push_back({binding, type});
    }

    // And what is declared has to be used: a write that never happens leaves
    // a stale texture without an error.
    if (writesOutput && !listed(module.bindings, OutputColor)) {
      error = "the pass declares 'write output' but the shader never stores to OutputColor";
      return false;
    }
    for (const uint32_t index : pass.reads)
      if (index != kRtxExternalEffectOutputTexture && !listed(module.bindings, UserRead + index)) {
        error = "the pass declares 'read " + name(index) + "' but the shader declares no REMIXFX_READ(REMIXFX_TEX_" +
                name(index) + ")";
        return false;
      }
    for (const uint32_t index : pass.writes)
      if (index != kRtxExternalEffectOutputTexture && !listed(module.bindings, UserWrite + index)) {
        error = "the pass declares 'write " + name(index) + "' but the shader declares no REMIXFX_WRITE(REMIXFX_TEX_" +
                name(index) + ")";
        return false;
      }

    // Both sides have to agree on the kind of descriptor, which Vulkan does
    // not check. The usual case: a file texture declared as Texture2D.
    for (const auto &slot : slots) {
      const auto declared = module.types.find(slot.binding);
      if (declared == module.types.end() || declared->second == slot.type)
        continue;
      if (slot.binding >= UserRead) {
        const bool write = slot.binding >= UserWrite;
        const uint32_t index = slot.binding - (write ? UserWrite : UserRead);
        const char *because = write ? "a pass target is a storage image"
                              : fromFile(index)
                                  ? "a file texture carries its own address mode and binds as a combined image sampler"
                                  : "a pass-written texture is sampled through the shared scene sampler";
        error = std::string(write ? "REMIXFX_WRITE" : "REMIXFX_READ") + "(REMIXFX_TEX_" + name(index) + ") declares " +
                shaderTypeName(declared->second) + " but " + because + ", so it must be " + shaderTypeName(slot.type);
        return false;
      }
      error = "binding " + std::to_string(slot.binding) + " is bound as " + descriptorTypeName(slot.type) +
              " but the shader declares " + descriptorTypeName(declared->second);
      return false;
    }
    return true;
  }

  std::string remixFxFileId(const std::string &fileName) {
    const std::string suffix = ".remixfx.slang";
    return endsWith(fileName, suffix) ? fileName.substr(0, fileName.size() - suffix.size()) : std::string();
  }
  std::string remixFxShaderFileName(const std::string &fileId, const std::string &entryPoint) {
    return fileId + ".remixfx." + entryPoint + ".spv";
  }

  RemixFxAssignments parseRemixFxAssignments(const std::string &text) {
    RemixFxAssignments out;
    std::istringstream stream(text);
    std::string entry;
    while (std::getline(stream, entry, ';')) {
      const auto equals = entry.find('=');
      if (equals == std::string::npos || !equals)
        continue;
      auto key = entry.substr(0, equals), value = entry.substr(equals + 1);
      const auto found = std::find_if(out.begin(), out.end(), [&](const auto &e) { return e.first == key; });
      if (found != out.end())
        found->second = std::move(value);
      else
        out.emplace_back(std::move(key), std::move(value));
    }
    return out;
  }
  std::string mergeRemixFxAssignments(const std::string &stored, const std::string &update) {
    std::string out;
    for (const auto &[key, value] : parseRemixFxAssignments(stored + ";" + update))
      out += (out.empty() ? "" : ";") + key + "=" + value;
    return out;
  }
  const std::string *findRemixFxAssignment(const RemixFxAssignments &assignments, const std::string &key) {
    const auto found =
        std::find_if(assignments.begin(), assignments.end(), [&](const auto &e) { return e.first == key; });
    return found != assignments.end() ? &found->second : nullptr;
  }
  bool remixFxEnabled(const RtxExternalEffectManifest &manifest, const RemixFxAssignments &states) {
    const auto *state = findRemixFxAssignment(states, manifest.id);
    return state ? *state == "1" : manifest.enabledByDefault;
  }
  std::vector<float> remixFxParameterValues(const RtxExternalEffectManifest &manifest,
                                            const RemixFxAssignments &values) {
    std::vector<float> out(manifest.parameterValueCount);
    for (const auto &parameter : manifest.parameters) {
      const auto at = out.begin() + parameter.valueOffset;
      std::copy(parameter.defaultValues.begin(), parameter.defaultValues.end(), at);
      if (const auto *text = findRemixFxAssignment(values, manifest.id + "/" + parameter.id)) {
        std::istringstream stream(*text);
        stream.imbue(std::locale::classic());
        std::vector<float> parsed;
        for (float value; stream >> value;)
          parsed.push_back(value);
        if (parsed.size() == parameter.valueCount &&
            std::all_of(parsed.begin(), parsed.end(), [](float value) { return std::isfinite(value); }))
          for (uint32_t i = 0; i < parameter.valueCount; ++i)
            at[i] = std::clamp(parsed[i], parameter.minValues[i], parameter.maxValues[i]);
      }
      if (parameter.type == RtxExternalEffectParameterType::Bool)
        *at = *at >= .5f ? 1.f : 0.f;
      else if (parameter.type == RtxExternalEffectParameterType::Int)
        *at = std::round(*at);
    }
    return out;
  }
} // namespace remix::postfx
