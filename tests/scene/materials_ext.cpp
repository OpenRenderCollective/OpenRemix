// The per-instance material (remixapi_InstanceInfoMaterialEXT) and dynamic
// textures.
#include "scene/blend_type.h"
#include "scene/emission.h"
#include "scene/fixtures.h"
#include "scene/opacity.h"
#include "scene/temporal.h"
#include <remix/remix_reflection_ext.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <thread>

using namespace remix::test;
namespace scene = remix::scene;

namespace {
  std::shared_ptr<scene::Material> drawn(remix::NativeResources &r, remixapi_MeshHandle mesh);
  void reflectionBinding() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1}; opaque.opacityConstant = 1; opaque.alphaTestType = 7;
    remixapi_MaterialReflectionBindingEXT binding{
        REMIXAPI_STRUCT_TYPE_MATERIAL_REFLECTION_BINDING_EXT, &opaque, 501, UINT64_MAX};
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; info.hash = 0x912; info.pNext = &binding;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    const auto first = drawn(r, quad(r, 0x913, handle));
    const auto receiver = r.draws().back().reflectionMaterial;
    require(r.materialReflection(receiver) == scene::ReflectionBinding{501, UINT64_MAX},
            "Opaque materials retain exact scene-scoped reflection identities");
    const auto boundMesh = quad(r, 0x916, handle);
    const auto replacement = material(r, 0x917, .2f, .3f, .4f);
    r.addModMaterial(info.hash, replacement);
    r.finishFrame();
    drawn(r, boundMesh);
    require(r.draws().back().material->tint[0] == .2f &&
                r.materialReflection(r.draws().back().reflectionMaterial) == scene::ReflectionBinding{501, UINT64_MAX},
            "Shading replacements preserve the source receiver's authored reflection assignment");
    r.clearModMaterials();
    auto frozenIdentity = [&] {
      r.finishFrame();
      drawn(r, boundMesh);
      scene::BakeScene snapshot;
      snapshot.ready = true;
      snapshot.draws.push_back(r.draws().back());
      snapshot.draws.back().classification = REMIXAPI_INSTANCE_STATIC_EXT;
      scene::freezeBakeScene(snapshot);
      return snapshot.contentHash;
    };
    const auto originalBake = frozenIdentity();
    const auto retained = r.createRetained(instance(boundMesh));
    r.finishFrame();
    r.drawRetained(nullptr);
    remixapi_BakeSceneInfoEXT bake{};
    bake.structSize = sizeof(bake); bake.version = REMIXAPI_BAKE_SCENE_VERSION_EXT;
    bake.sceneId = 501; bake.revision = 1; bake.sceneScale = 1;
    bake.state = REMIXAPI_BAKE_SCENE_READY_EXT; bake.instanceCount = 1; bake.instances = &retained;
    r.setBakeScene(&bake);
    const auto captured = r.bakeScene();
    remix::NativeResources published;
    r.publishFrame(published);
    binding.volumeId = 3;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0x914, handle)) == first && !first->retired &&
                r.materialReflection(receiver) == scene::ReflectionBinding{501, 3} &&
                published.materialReflection(receiver) == scene::ReflectionBinding{501, UINT64_MAX},
            "Binding-only updates preserve shading ownership and independently published frame metadata");
    r.finishFrame();
    r.drawRetained(nullptr);
    require(r.retainedStatistics().resolved == 0 &&
                r.materialReflection(r.draws().back().reflectionMaterial).volumeId == 3,
            "Cached retained receivers resolve against current binding metadata without geometry replacement");
    r.setBakeScene(&bake);
    require(r.bakeScene() == captured,
            "Binding metadata updates reuse the actual frozen bake snapshot and receiver ownership");
    require(frozenIdentity() == originalBake,
            "Changing only the receiver reflection binding preserves frozen diffuse lighting identity");
    binding.sceneId = 0;
    rejected([&] { r.createMaterial(info, handle); });
    binding.sceneId = 501; binding.volumeId = 0;
    rejected([&] { r.createMaterial(info, handle); });
    binding.sceneId = 0;
    r.createMaterial(info, handle);
    drawn(r, quad(r, 0x915, handle));
    require(r.materialReflection(receiver).volumeId == 0 &&
                published.materialReflection(receiver).volumeId == UINT64_MAX,
            "Zero binding explicitly retains ordinary local reflection selection");
    binding.sceneId = 501; binding.volumeId = 3;
    opaque.albedoConstant = {.3f, .4f, .5f};
    r.createMaterial(info, handle);
    const auto refreshed = drawn(r, boundMesh);
    require(refreshed != first && refreshed->tint[0] == .3f &&
                r.materialReflection(receiver) == scene::ReflectionBinding{501, 3},
            "A shading refresh replaces shader resources while retaining the receiver assignment");
    remix::NativeResources refreshedFrame;
    r.publishFrame(refreshedFrame);
    r.destroyMaterial(handle);
    require(r.materialReflection(receiver) == scene::ReflectionBinding{} &&
                refreshedFrame.materialReflection(receiver) == scene::ReflectionBinding{501, 3},
            "Material destruction clears future bindings without mutating an already published frame");
    info.pNext = &opaque;
    r.createMaterial(info, handle);
    require(r.materialReflection(receiver) == scene::ReflectionBinding{},
            "Reusing an unbound material hash cannot inherit a destroyed receiver assignment");
    info.pNext = &binding;
    r.createMaterial(info, handle);
    r.destroyRetained(&retained, 1);
    r.reset();
    require(r.materialReflection(receiver) == scene::ReflectionBinding{} &&
                refreshedFrame.materialReflection(receiver) == scene::ReflectionBinding{501, 3},
            "Scene reset clears binding metadata while published frames retain their own ownership");
  }
  void replacementKeys() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    uint64_t keys[] = {0, 901, 901, 902, 900, 800};
    remixapi_MaterialReplacementKeysEXT alternates{};
    alternates.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_REPLACEMENT_KEYS_EXT;
    alternates.count = 6;
    alternates.keys = keys;
    remixapi_MaterialInfoReplacementHashEXT primary{};
    primary.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_REPLACEMENT_HASH_EXT;
    primary.materialHash = 900;
    primary.pNext = &alternates;
    opaque.pNext = &primary;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 800;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    const auto mesh = quad(r, 810, handle);
    const auto original = drawn(r, mesh);
    require(original->replacementKeys == std::vector<uint64_t>({901, 902}),
            "Alternate material keys omit zero, duplicates and the primary key");
    keys[1] = 999;
    require(original->replacementKeys[0] == 901, "Material creation must own its alternate key array");
    const auto strong = material(r, 820, .2f, .3f, .4f);
    const auto weak = material(r, 821, .6f, .7f, .8f);
    r.addModMaterial(902, weak);
    r.finishFrame();
    require(drawn(r, mesh)->tint[0] == .6f,
            "An available alternate applies while the preferred key is unavailable");
    r.addModMaterial(901, strong);
    r.finishFrame();
    require(drawn(r, mesh)->tint[0] == .2f, "The first available alternate replaces the material");
    r.addModMaterial(900, weak);
    r.finishFrame();
    require(drawn(r, mesh)->tint[0] == .6f, "The single source key takes priority over alternate keys");
    r.addModMaterial(800, strong);
    r.finishFrame();
    require(drawn(r, mesh)->tint[0] == .2f, "The material's own key retains highest priority");
    r.clearModMaterials();
    r.addModMaterial(902, weak);
    r.finishFrame();
    require(drawn(r, mesh)->tint[0] == .6f, "An absent preferred key permits a compatibility fallback");
    r.clearModMaterials();
    const auto retained = r.createRetained(instance(mesh));
    remixapi_BakeSceneInfoEXT bake{};
    bake.structSize = sizeof(bake);
    bake.version = REMIXAPI_BAKE_SCENE_VERSION_EXT;
    bake.sceneId = bake.revision = 1;
    bake.sceneScale = 1;
    bake.state = REMIXAPI_BAKE_SCENE_READY_EXT;
    bake.instanceCount = 1;
    bake.instances = &retained;
    r.setBakeScene(&bake);
    const auto snapshot = r.bakeScene();
    alternates.count = 33;
    rejected([&] { r.createMaterial(info, handle); });
    alternates.count = 1;
    alternates.keys = nullptr;
    rejected([&] { r.createMaterial(info, handle); });
    alternates.count = 0;
    r.createMaterial(info, handle);
    r.finishFrame();
    require(drawn(r, mesh)->replacementKeys.empty() && original->replacementKeys.size() == 2,
            "Empty aliases replace live metadata without mutating an existing material");
    r.finishFrame();
    r.drawRetained(nullptr);
    require(r.retained(retained)->records.front().material->replacementKeys.empty(),
            "Retained instances refresh after the material's alternate keys change");
    r.setBakeScene(&bake);
    require(snapshot && r.bakeScene()->contentHash == snapshot->contentHash &&
                snapshot->draws.front().material->replacementKeys.size() == 2,
            "Matching metadata preserves transport identity and immutable snapshot metadata");
  }

  std::shared_ptr<scene::Material> drawn(remix::NativeResources &r, remixapi_MeshHandle mesh) {
    auto info = instance(mesh);
    r.drawInstance(info);
    return r.draws().back().material;
  }

  void materialOverride() {
    remix::NativeResources r;
    auto own = material(r, 1, 1, 0, 0), other = material(r, 2, 0, 1, 0);
    auto mesh = quad(r, 3, own);
    const auto ownMaterial = drawn(r, mesh);
    remixapi_InstanceInfoMaterialEXT override{};
    override.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_EXT;
    override.material = other;
    remixapi_Transform locals[2] = {};
    for (auto &local : locals)
      local.matrix[0][0] = local.matrix[1][1] = local.matrix[2][2] = 1;
    remixapi_InstanceInfoGpuInstancingEXT instancing{};
    instancing.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT;
    instancing.pNext = &override;
    instancing.instanceTransforms_values = locals;
    instancing.instanceTransforms_count = 2;
    auto info = instance(mesh);
    info.pNext = &instancing;
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws().size() == 2, "Instanced override draw count");
    const auto otherMaterial = r.draws()[0].material;
    require(otherMaterial != ownMaterial && r.draws()[1].material == otherMaterial,
            "DrawInstance ignored the material override");
    // Same chain through a retained instance: the same material.
    const uint64_t retained = r.createRetained(info);
    r.finishFrame();
    r.drawRetained(nullptr);
    require(r.draws().size() == 2 && r.draws()[0].material == otherMaterial && r.draws()[1].material == otherMaterial,
            "Retained and immediate overrides disagree");
    r.destroyRetained(&retained, 1);
    // A null handle keeps the mesh's own material.
    override.material = nullptr;
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws()[0].material == ownMaterial, "Null override replaced the material");
    // A dead handle keeps the mesh's own material, without an error.
    override.material = other;
    r.destroyMaterial(other);
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws().size() == 2 && r.draws()[0].material == ownMaterial, "Dead override not ignored");
    // A handle that was never a material is ignored the same way.
    override.material = reinterpret_cast<remixapi_MaterialHandle>(uintptr_t(0x1234));
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws()[0].material == ownMaterial, "Unknown override not ignored");
    // Hidden instances draw nothing with or without the override.
    info.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN;
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws().empty(), "Hidden override drawn");
  }
  // remixapi_TextureInfoDynamicEXT / remixapi_UpdateTextureEXT: the texture
  // and what was made from it stay; only the pixels change.
  void dynamicTexture() {
    remix::NativeResources r;
    const uint8_t red[4][4] = {
        {0, 0, 255, 255}, {0, 0, 255, 255}, {0, 0, 255, 255}, {0, 0, 255, 255}}; // B8G8R8A8
    remixapi_TextureInfoDynamicEXT dynamic{};
    dynamic.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT;
    dynamic.dynamic = 1;
    remixapi_TextureInfoGenerateMipsEXT mips{};
    mips.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT;
    mips.generate = 1;
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.pNext = &dynamic;
    info.hash = 0x51;
    info.format = REMIXAPI_FORMAT_B8G8R8A8_SRGB;
    info.width = info.height = 2;
    info.depth = info.mipLevels = 1;
    info.data = red;
    info.dataSize = sizeof(red);
    remixapi_TextureHandle handle{}, plain{};
    // Generated mips, made again from each update (animated maps).
    dynamic.pNext = &mips;
    info.hash = 0x55;
    remixapi_TextureHandle mipped{};
    r.createTexture(info, mipped);
    {
      remixapi_MaterialInfoOpaqueEXT o{};
      o.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      o.albedoConstant = {1, 1, 1};
      o.opacityConstant = 1;
      o.alphaTestType = 7;
      remixapi_MaterialInfo m{};
      m.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      m.pNext = &o;
      m.hash = 0x56;
#ifdef _WIN32
      m.albedoTexture = L"0x55";
#else
      m.albedoTexture = "0x55";
#endif
      remixapi_MaterialHandle mh{};
      r.createMaterial(m, mh);
      const auto t = drawn(r, quad(r, 0x57, mh))->texture;
      require(t->dynamic && t->pixels.mips.size() == 2 && t->pixels.mips[1][0] == 255,
              "Dynamic texture with mips");
      const uint8_t green[16] = {0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255};
      r.updateTexture(mipped, 0, 0, 2, 2, REMIXAPI_FORMAT_R8G8B8A8_UNORM, green, 8);
      std::lock_guard lock(t->updates->lock);
      require(t->pixels.mips.size() == 2 && t->pixels.mips[1][0] == 0 && t->pixels.mips[1][1] == 255 &&
                  t->updates->dirty[0] == 0 && t->updates->dirty[2] == 2 && t->updates->dirty[3] == 2,
              "Mips made again from an update");
    }
    info.hash = 0x51;
    // One uncompressed level only.
    dynamic.pNext = nullptr;
    info.format = REMIXAPI_FORMAT_BC1_RGB_SRGB;
    rejected([&] { r.createTexture(info, handle); });
    info.format = REMIXAPI_FORMAT_B8G8R8A8_SRGB;
    r.createTexture(info, handle);
    info.pNext = nullptr;
    info.hash = 0x52;
    r.createTexture(info, plain);

    // An unlit material of it (self-illuminated, emitting), alpha-tested.
    remixapi_MaterialInfoSelfIlluminationEXT self{};
    self.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_SELF_ILLUMINATION_EXT;
    self.maskScale = 1;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.pNext = &self;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 4; // greater
    opaque.alphaReferenceValue = 128;
    remixapi_MaterialInfo materialInfo{};
    materialInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    materialInfo.pNext = &opaque;
    materialInfo.hash = 0x53;
#ifdef _WIN32
    materialInfo.albedoTexture = L"0x51";
#else
    materialInfo.albedoTexture = "0x51";
#endif
    materialInfo.emissiveIntensity = 1;
    materialInfo.emissiveColorConstant = {1, 1, 1};
    remixapi_MaterialHandle material{};
    r.createMaterial(materialInfo, material);
    const auto mesh = quad(r, 0x54, material);
    auto info2 = instance(mesh);
    info2.doubleSided = 1;
    r.drawInstance(info2);
    const scene::Draw draw = r.draws().back();
    const auto texture = draw.material->texture;
    require(texture->dynamic && texture->updates && texture->pixels.mips.size() == 1 &&
                texture->pixels.mips[0][0] == 255 && texture->pixels.mips[0][2] == 0,
            "Dynamic texture creation");
    const uint64_t fingerprint = texture->fingerprint(),
                   signature = scene::TemporalHistory::materialSignature(draw);

    // Estimates of the first image.
    scene::SurfaceEmissionCache emission;
    const std::array<float, 4> uv{1, 1, 0, 0};
    const auto first = emission.reduce(draw, uv);
    require(first->size() == 2 && (*first)[0].radiance[0] > .9f && (*first)[0].radiance[1] == 0,
            "Dynamic texture emission of the first image");
    scene::OpacityCache opacity;
    const auto partition = opacity.partition(draw, uv);
    require(partition->reasons[scene::OpacityPartition::Solid] == 0 &&
                partition->reasons[scene::OpacityPartition::TextureCutout] == 2,
            "A dynamic texture's opaque texels were proven opaque");

    // The same pixels: no update. Other handles, regions and formats: rejected.
    r.updateTexture(handle, 0, 0, 2, 2, REMIXAPI_FORMAT_B8G8R8A8_SRGB, red, 8);
    require(texture->updates->revision == 0, "An unchanged image counted as an update");
    rejected([&] { r.updateTexture(plain, 0, 0, 2, 2, REMIXAPI_FORMAT_B8G8R8A8_SRGB, red, 8); });
    rejected([&] { r.updateTexture(handle, 1, 0, 2, 2, REMIXAPI_FORMAT_B8G8R8A8_SRGB, red, 8); });
    rejected([&] { r.updateTexture(handle, 0, 0, 2, 2, REMIXAPI_FORMAT_BC1_RGB_SRGB, red, 8); });
    rejected([&] { r.updateTexture(handle, 0, 0, 2, 2, REMIXAPI_FORMAT_B8G8R8A8_SRGB, red, 4); });

    // The bottom row turns green (R8G8B8A8 this time, with a row pitch).
    const uint8_t rows[2][12] = {{255, 0, 0, 255, 255, 0, 0, 255, 9, 9, 9, 9},
                                 {0, 255, 0, 255, 0, 255, 0, 255, 9, 9, 9, 9}};
    r.updateTexture(handle, 0, 0, 2, 2, REMIXAPI_FORMAT_R8G8B8A8_UNORM, rows, 12);
    {
      std::lock_guard lock(texture->updates->lock);
      const auto &u = *texture->updates;
      require(u.revision == 1 && u.dirty[0] == 0 && u.dirty[1] == 1 && u.dirty[2] == 2 && u.dirty[3] == 2,
              "Changed region of an update");
      const uint8_t expected[16] = {255, 0, 0, 255, 255, 0, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255};
      require(std::memcmp(texture->pixels.mips[0].data(), expected, 16) == 0, "Updated pixels");
    }
    // Nothing else changed: the same texture and material objects, the same
    // fingerprint and material signature.
    r.finishFrame();
    r.drawInstance(info2);
    require(r.draws().back().material == draw.material && r.draws().back().material->texture == texture &&
                texture->fingerprint() == fingerprint &&
                scene::TemporalHistory::materialSignature(r.draws().back()) == signature &&
                texture->pixels.srgb,
            "An update changed the texture's identity");
    // The emissive estimate is the first image's until it is old enough, for
    // this surface and for a new one of the same material.
    require(emission.reduce(draw, uv) == first, "Emission was estimated again at once");
    scene::Draw other = draw;
    other.surface = std::make_shared<scene::Surface>(*draw.surface);
    const auto fresh = emission.reduce(other, uv);
    require(fresh->size() == 2 && (*fresh)[0].radiance == (*first)[0].radiance &&
                (*fresh)[1].radiance == (*first)[1].radiance,
            "A new surface did not keep the material's estimate");
    std::this_thread::sleep_for(
        std::chrono::milliseconds(int(REMIXAPI_DYNAMIC_TEXTURE_EMISSION_SECONDS_EXT * 1000) + 50));
    const auto second = emission.reduce(draw, uv);
    float sum[3] = {};
    for (const auto &triangle : *second)
      for (int c = 0; c < 3; ++c)
        sum[c] += triangle.radiance[c];
    require(second != first && sum[0] > .5f && sum[1] > .5f && sum[2] == 0,
            "Emission did not follow the new image");
    require(emission.reduce(draw, uv) == second, "Emission of an unchanged image was estimated again");
    // A direct estimate reads the current pixels.
    r.updateTexture(handle, 0, 0, 2, 2, REMIXAPI_FORMAT_B8G8R8A8_SRGB, red, 8);
    const float transform[4] = {1, 1, 0, 0};
    const auto direct = scene::triangleEmission(draw, 0, transform);
    require(direct[0] > .9f && direct[1] == 0, "Direct emission estimate of a dynamic texture");
    // CreateTexture under the hash is a new texture; the material keeps its own.
    info.pNext = &dynamic;
    info.hash = 0x51;
    r.createTexture(info, handle);
    r.finishFrame();
    r.drawInstance(info2);
    require(r.draws().back().material->texture == texture,
            "CreateTexture replaced a material's dynamic texture");
  }

  // remixapi_MaterialPbrRemapEXT and the SSBump normal encoding.
  void pbrRemap() {
    remix::NativeResources r;
    const auto texturePath = std::filesystem::path("0x61").native();
    const uint8_t texel[4] = {0, 0, 255, 128};
    remixapi_TextureInfo texture{};
    texture.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    texture.hash = 0x61;
    texture.format = REMIXAPI_FORMAT_B8G8R8A8_SRGB;
    texture.width = texture.height = texture.depth = texture.mipLevels = 1;
    texture.data = texel;
    texture.dataSize = sizeof(texel);
    remixapi_TextureHandle textureHandle;
    r.createTexture(texture, textureHandle);
    remixapi_MaterialNormalEncodingEXT encoding{};
    encoding.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_ENCODING_EXT;
    encoding.encoding = 4;
    remixapi_MaterialPbrRemapEXT remap{};
    remap.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_REMAP_EXT;
    remap.pNext = &encoding;
    remap.roughness = {3, 1, 1, 2, 1, 149};
    remap.metallic = {0, 0, 0, 1, 0, 1};
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.pNext = &remap;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.roughnessTexture = texturePath.c_str();
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0x60;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    const auto made = drawn(r, quad(r, 0x62, handle));
    const auto &rough = made->remap[0];
    require(made->normalEncoding == 4 && rough.channel == 3 && rough.invert && rough.curve == 1 &&
                rough.exponent == 2 && rough.bias == 1 && rough.scale == 149 && made->remap[1].identity() && made->pbr,
            "PBR remap fields");
    remap.roughness.channel = 4;
    rejected([&] { r.createMaterial(info, handle); });
    remap.roughness.channel = 0;
    remap.roughness.exponent = 16;
    rejected([&] { r.createMaterial(info, handle); });
    remap.roughness.exponent = 1;
    encoding.encoding = 6;
    rejected([&] { r.createMaterial(info, handle); });

    // Water (encoding 5): scroll rates; no roughness or metallic map beside.
    remixapi_MaterialNormalScrollEXT scroll{};
    scroll.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_SCROLL_EXT;
    scroll.pNext = &encoding;
    scroll.layers = 3;
    scroll.base[0] = .05f;
    scroll.layer2[1] = 2.6e-4f;
    opaque.pNext = &scroll;
    encoding.encoding = 5;
    rejected([&] { r.createMaterial(info, handle); }); // a roughness map
    opaque.roughnessTexture = nullptr;
    info.normalTexture = texturePath.c_str();
    info.hash = 0x63;
    r.createMaterial(info, handle);
    const auto water = drawn(r, quad(r, 0x64, handle));
    require(water->normalEncoding == 5 && water->scrollLayers == 3 && water->scroll[0] == .05f &&
                water->scroll[5] == 2.6e-4f,
            "Water scroll fields");
    scroll.layers = 2;
    rejected([&] { r.createMaterial(info, handle); });
    scroll.layers = 1;
    encoding.encoding = 2;
    rejected([&] { r.createMaterial(info, handle); }); // scroll without encoding 5

    // Water along a flow map, in place of the scroll.
    remixapi_MaterialNormalFlowEXT flow{};
    flow.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_FLOW_EXT;
    flow.pNext = &encoding;
    flow.flowTexture = flow.noiseTexture = texturePath.c_str();
    flow.flowU[1] = 2;
    flow.flowV[2] = .25f;
    flow.noiseScale = .08f;
    flow.rate = .875f;
    flow.distance = .075f;
    flow.strength = .4f;
    opaque.pNext = &flow;
    encoding.encoding = 5;
    info.hash = 0x641;
    r.createMaterial(info, handle);
    const auto flowing = drawn(r, quad(r, 0x642, handle));
    require(flowing->normalFlow && flowing->normalFlow->flow && flowing->normalFlow->noise &&
                flowing->normalFlow->transform[0][1] == 2 && flowing->normalFlow->transform[1][2] == .25f &&
                flowing->normalFlow->noiseScale == .08f && flowing->normalFlow->rate == .875f &&
                flowing->normalFlow->distance == .075f && flowing->normalFlow->strength == .4f,
            "Water flow fields");
    flow.noiseTexture = nullptr;
    rejected([&] { r.createMaterial(info, handle); }); // both maps are needed
    flow.noiseTexture = texturePath.c_str();
    flow.rate = std::numeric_limits<float>::infinity();
    rejected([&] { r.createMaterial(info, handle); });
    flow.rate = .875f;
    flow.pNext = &scroll;
    rejected([&] { r.createMaterial(info, handle); }); // a flow or a scroll
    flow.pNext = &encoding;
    encoding.encoding = 2;
    rejected([&] { r.createMaterial(info, handle); }); // flow without encoding 5

    // A translucent body (no thin wall, a measurement distance): PBR, its
    // refractive index and distance kept; a thin wall stays a tinted sheet.
    remixapi_MaterialInfoTranslucentEXT body{};
    body.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    body.refractiveIndex = 1.333f;
    body.transmittanceColor = {.1f, .4f, .5f};
    body.transmittanceMeasurementDistance = 300;
    remixapi_MaterialInfo bodyInfo{};
    bodyInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    bodyInfo.pNext = &body;
    bodyInfo.hash = 0x65;
    r.createMaterial(bodyInfo, handle);
    const auto water2 = drawn(r, quad(r, 0x66, handle));
    require(water2->transmission && water2->translucent && water2->pbr && water2->refractiveIndex == 1.333f &&
                water2->transmittanceDistance == 300 && water2->tint[1] == .4f,
            "Translucent body fields");
    body.thinWallThickness_hasvalue = 1;
    bodyInfo.hash = 0x67;
    r.createMaterial(bodyInfo, handle);
    const auto sheet = drawn(r, quad(r, 0x68, handle));
    const auto originalBody = body;
    const auto originalBodyInfo = bodyInfo;
    require(sheet->transmission && !sheet->pbr && sheet->transmittanceDistance == 0,
            "Thin translucent sheet");
    body.thinWallThickness_value = .25f;
    bodyInfo.hash = 0x671;
    r.createMaterial(bodyInfo, handle);
    const auto measuredSheet = drawn(r, quad(r, 0x681, handle));
    require(measuredSheet->thinWallThickness == .25f && measuredSheet->transmittanceDistance == 300 &&
                measuredSheet->refractiveIndex == 1.333f,
            "A positive measured sheet retains finite thickness and optical units");
    remixapi_MaterialTransmittanceScrollEXT tintScroll{};
    tintScroll.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_TRANSMITTANCE_SCROLL_EXT;
    tintScroll.pNext = &body;
    tintScroll.rate[0] = .125f;
    tintScroll.rate[1] = -.25f;
    bodyInfo.pNext = &tintScroll;
    bodyInfo.hash = 0x682;
    r.createMaterial(bodyInfo, handle);
    const auto scrollingSheet = drawn(r, quad(r, 0x683, handle));
    require(scrollingSheet->transmittanceScroll[0] == .125f && scrollingSheet->transmittanceScroll[1] == -.25f,
            "Measured sheets retain independent signed tint scroll rates");
    tintScroll.rate[0] = std::numeric_limits<float>::infinity();
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    tintScroll.rate[0] = .125f;
    remixapi_MaterialBakeTintAverageEXT average{};
    average.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_BAKE_TINT_AVERAGE_EXT;
    average.pNext = &tintScroll;
    average.axes = REMIXAPI_MATERIAL_BAKE_TINT_U_EXT;
    bodyInfo.pNext = &average;
    bodyInfo.hash = 0x684;
    r.createMaterial(bodyInfo, handle);
    require(drawn(r, quad(r, 0x685, handle))->bakeTintAxes == 1, "Material retains explicit optical tint bake axes");
    average.axes = 4;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    average.axes = 3;
    body.thinWallThickness_value = 0;
    rejected([&] { r.createMaterial(bodyInfo, handle); }); // no containing-body texture model
    bodyInfo.pNext = &body;
    body.thinWallThickness_value = -1;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body.thinWallThickness_value = std::numeric_limits<float>::quiet_NaN();
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body.thinWallThickness_value = 0;
    remixapi_MaterialBakeBoundaryEXT boundary{};
    boundary.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_BAKE_BOUNDARY_EXT;
    boundary.pNext = &body;
    boundary.smoothBoundary = 1;
    bodyInfo.pNext = &boundary;
    rejected([&] { r.createMaterial(bodyInfo, handle); }); // no measured body
    body.thinWallThickness_value = .25f;
    bodyInfo.hash = 0x672;
    r.createMaterial(bodyInfo, handle);
    require(drawn(r, quad(r, 0x682, handle))->bakeSmoothBoundary,
            "Measured sheets can explicitly freeze their mean optical interface");
    body.thinWallThickness_value = 0;
    body.thinWallThickness_hasvalue = 0;
    bodyInfo.hash = 0x69;
    r.createMaterial(bodyInfo, handle);
    const auto mean = drawn(r, quad(r, 0x70, handle));
    require(mean->bakeSmoothBoundary && !water2->bakeSmoothBoundary,
            "Mean-interface baking is explicit and leaves older material definitions intact");
    body.refractiveIndex = 5;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body.refractiveIndex = 1.333f;
    body.transmittanceMeasurementDistance = 1e-20f;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body.transmittanceMeasurementDistance = 300;
    body.transmittanceColor.x = -1;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body.transmittanceColor.x = .1f;
    boundary.smoothBoundary = 2;
    rejected([&] { r.createMaterial(bodyInfo, handle); });
    body = originalBody;
    bodyInfo = originalBodyInfo;
    require(sheet->transmission && !sheet->pbr && sheet->transmittanceDistance == 0, "Thin translucent sheet");

    // Caustics: translucent materials with a normal map, water and glass alike.
    require(!water2->caustics && !sheet->caustics, "Caustics without a normal map");
#ifdef _WIN32
    bodyInfo.normalTexture = L"0x61";
#else
    bodyInfo.normalTexture = "0x61";
#endif
    body.thinWallThickness_hasvalue = 0;
    bodyInfo.hash = 0x69;
    r.createMaterial(bodyInfo, handle);
    require(drawn(r, quad(r, 0x6a, handle))->caustics, "Water with a normal map has caustics");
    body.thinWallThickness_hasvalue = 1;
    bodyInfo.hash = 0x6b;
    r.createMaterial(bodyInfo, handle);
    require(drawn(r, quad(r, 0x6c, handle))->caustics, "Glass with a normal map has caustics");
    remixapi_MaterialInfoOpaqueEXT plain{};
    plain.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    plain.opacityConstant = 1;
    remixapi_MaterialInfo plainInfo{};
    plainInfo.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    plainInfo.pNext = &plain;
    plainInfo.normalTexture = bodyInfo.normalTexture;
    plainInfo.hash = 0x6d;
    r.createMaterial(plainInfo, handle);
    require(!drawn(r, quad(r, 0x6e, handle))->caustics, "Caustics on an opaque material");

  }

  // A thin film: the opaque info's legacy thickness fields, then
  // remixapi_MaterialIridescenceEXT, validated and part of the material's identity.
  // remixapi_MaterialInfoPaintFinishEXT: an opaque material's flag, 0 or 1.
  void paintFinish() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 0, 0};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.roughnessConstant = .15f;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0x7a0;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    require(!drawn(r, quad(r, 0x7a1, handle))->paintFinish, "No paint finish by default");
    remixapi_MaterialInfoPaintFinishEXT finish{REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PAINT_FINISH_EXT, &opaque, 1};
    info.pNext = &finish;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0x7a2, handle))->paintFinish, "Paint finish");
    finish.enabled = 0;
    r.createMaterial(info, handle);
    require(!drawn(r, quad(r, 0x7a3, handle))->paintFinish, "Paint finish off");
    finish.enabled = 2;
    rejected([&] { r.createMaterial(info, handle); });
    finish.enabled = 1;
    finish.pNext = nullptr; // no opaque material
    rejected([&] { r.createMaterial(info, handle); });
  }

  void iridescence() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0x70;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0x71, handle))->iridescence.strength == 0, "No film by default");
    opaque.thinFilmThickness_hasvalue = 1;
    opaque.thinFilmThickness_value = 350;
    r.createMaterial(info, handle);
    auto legacy = drawn(r, quad(r, 0x72, handle));
    require(legacy->iridescence.strength == 1 && legacy->iridescence.thickness == 350 &&
                legacy->iridescence.ior == 1.5f && legacy->pbr,
            "Legacy thin film");
    opaque.alphaIsThinFilmThickness = 1;
    opaque.opacityConstant = .5f;
    r.createMaterial(info, handle);
    auto alpha = drawn(r, quad(r, 0x73, handle));
    require(alpha->iridescence.fromAlpha && alpha->tint[3] == 1 && !alpha->translucent && alpha->compare == 7,
            "Thickness from albedo alpha makes the material opaque");
    opaque.alphaIsThinFilmThickness = 0;
    opaque.opacityConstant = 1;

    remixapi_MaterialIridescenceEXT film{};
    film.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_IRIDESCENCE_EXT;
    film.pNext = &opaque;
    film.strength = .75f;
    film.filmRefractiveIndex = 2.4f;
    film.thickness = 600;
    film.thicknessMin = 200;
    film.thicknessMax = 1200;
    film.flowAmplitude = 300;
    film.flowScale = 2;
    film.flowSpeed = -.5f;
    film.structural = .5f;
    info.pNext = &film;
    r.createMaterial(info, handle);
    const auto made = drawn(r, quad(r, 0x74, handle));
    const auto &f = made->iridescence;
    require(f.strength == .75f && f.ior == 2.4f && f.thickness == 600 && f.min == 200 && f.max == 1200 &&
                f.flowAmplitude == 300 && f.flowScale == 2 && f.flowSpeed == -.5f && f.structural == .5f &&
                !f.thicknessTexture,
            "Iridescence fields");
    film.structural = .25f;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0x75, handle))->iridescence.structural == .25f, "A changed film replaces the material");
    auto reject = [&](float &field, float bad) {
      const float good = field;
      field = bad;
      rejected([&] { r.createMaterial(info, handle); });
      field = good;
    };
    reject(film.strength, 1.5f);
    reject(film.filmRefractiveIndex, .9f);
    reject(film.thickness, 2500);
    reject(film.thicknessMin, 1300); // above the maximum
    reject(film.flowScale, 0);
    reject(film.structural, -1);
    reject(film.flowSpeed, std::numeric_limits<float>::quiet_NaN());
    // The film alone makes a plain material PBR: a film is a reflection.
    const float roughness = opaque.roughnessConstant, metallic = opaque.metallicConstant;
    opaque.roughnessConstant = opaque.metallicConstant = 0;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0x76, handle))->pbr, "A film alone selects PBR shading");
    opaque.roughnessConstant = roughness;
    opaque.metallicConstant = metallic;
    // Glass and water take a film too: a smooth dielectric under it.
    remixapi_MaterialInfoTranslucentEXT glass{};
    glass.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    glass.refractiveIndex = 1.5f;
    glass.transmittanceColor = {1, 1, 1};
    glass.thinWallThickness_hasvalue = 1;
    film.pNext = &glass;
    r.createMaterial(info, handle);
    const auto filmedGlass = drawn(r, quad(r, 0x77, handle));
    require(filmedGlass->transmission && filmedGlass->pbr && filmedGlass->iridescence.strength == .75f &&
                filmedGlass->roughness == .04f && filmedGlass->metallic == 0,
            "A film on a translucent material");
    // Portals take none.
    remixapi_MaterialInfoPortalEXT portal{};
    portal.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PORTAL_EXT;
    film.pNext = &portal;
    rejected([&] { r.createMaterial(info, handle); });
  }
  // A mod's partial override (an `over` of a captured material: XashRT's PBR
  // materials given a film in Remix Studio) changes only the parts it
  // authors; the game's values stay for the rest.
  void partialMod() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.roughnessConstant = 0;
    opaque.metallicConstant = 1;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0x90;
    remixapi_MaterialHandle game, glass, mod;
    r.createMaterial(info, game);
    // The mod's material: its film, and defaults for what it does not author.
    remixapi_MaterialInfoOpaqueEXT plain = opaque;
    plain.roughnessConstant = .5f;
    plain.metallicConstant = 0;
    remixapi_MaterialIridescenceEXT film{};
    film.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_IRIDESCENCE_EXT;
    film.pNext = &plain;
    film.strength = 1;
    film.filmRefractiveIndex = 2.4f;
    film.thickness = 450;
    film.thicknessMin = 100;
    film.thicknessMax = 800;
    film.flowScale = 1;
    remixapi_MaterialInfo modInfo = info;
    modInfo.pNext = &film;
    modInfo.hash = 0x91;
    r.createMaterial(modInfo, mod);
    r.addModMaterial(0x90, mod, scene::ModParts::film);
    auto merged = drawn(r, quad(r, 0x92, game));
    require(merged->roughness == 0 && merged->metallic == 1 && merged->pbr && merged->iridescence.strength == 1 &&
                merged->iridescence.thickness == 450,
            "A partial override keeps the game's PBR values");
    // A full replacement takes the mod's own.
    r.addModMaterial(0x90, mod);
    r.finishFrame();
    auto replaced = drawn(r, quad(r, 0x93, game));
    require(replaced->roughness == .5f && replaced->metallic == 0 && replaced->iridescence.strength == 1,
            "A full replacement takes the mod's values");
    // The game's glass stays glass under a film-only override.
    remixapi_MaterialInfoTranslucentEXT body{};
    body.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    body.refractiveIndex = 1.33f;
    body.transmittanceColor = {.8f, .9f, 1};
    body.transmittanceMeasurementDistance = 2;
    remixapi_MaterialInfo glassInfo = info;
    glassInfo.pNext = &body;
    glassInfo.hash = 0x94;
    r.createMaterial(glassInfo, glass);
    r.addModMaterial(0x94, mod, scene::ModParts::film);
    r.finishFrame();
    auto water = drawn(r, quad(r, 0x95, glass));
    require(water->transmission && water->transmittanceDistance == 2 && water->refractiveIndex == 1.33f &&
                water->tint[2] == 1 && water->iridescence.strength == 1 && water->roughness == .04f,
            "A partial override keeps the game's glass");
  }

  remixapi_Path name(const char *text) {
#ifdef _WIN32
    static std::wstring names[8];
    static int next = 0;
    auto &out = names[next++ % 8];
    out.assign(text, text + std::strlen(text));
    return out.c_str();
#else
    return text;
#endif
  }
  void rgbaTexture(remix::NativeResources &r, uint64_t hash, remixapi_Format format) {
    const uint8_t texels[16] = {200, 100, 50, 255, 10, 20, 30, 40, 1, 2, 3, 4, 5, 6, 7, 8};
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash = hash;
    info.format = format;
    info.width = info.height = 2;
    info.depth = info.mipLevels = 1;
    info.data = texels;
    info.dataSize = sizeof(texels);
    remixapi_TextureHandle handle{};
    r.createTexture(info, handle);
  }
  // remixapi_MaterialGradientMapEXT: validated, the albedo read as stored,
  // the material opaque.
  void gradientMap() {
    remix::NativeResources r;
    rgbaTexture(r, 0x91, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    rgbaTexture(r, 0x92, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    rgbaTexture(r, 0x93, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    rgbaTexture(r, 0x96, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    remixapi_MaterialGradientMapEXT g{};
    g.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_GRADIENT_MAP_EXT;
    g.gradientTexture = name("0x92");
    g.detailTexture = name("0x93");
    g.skinRow = 3;
    g.clothRow = 17;
    g.spriteOffset[0] = .5f;
    g.detailU[0] = 4;
    g.detailV[1] = 4;
    g.bloodColor = {.15f, 0, 0};
    g.bloodRange[0] = .1f;
    g.bloodRange[1] = .9f;
    g.burnTexture = name("0x96");
    g.burnStrength = .25f;
    remixapi_MaterialInfoOpaqueEXT o{};
    o.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    o.pNext = &g;
    o.albedoConstant = {1, 1, 1};
    o.opacityConstant = 1;
    o.alphaTestType = 4;
    o.alphaReferenceValue = 128;
    remixapi_MaterialInfo m{};
    m.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    m.pNext = &o;
    m.hash = 0x94;
    m.albedoTexture = name("0x91");
    m.filterMode = 1;
    remixapi_MaterialHandle handle{};
    r.createMaterial(m, handle);
    const auto material = drawn(r, quad(r, 0x95, handle));
    require(material->gradient && material->gradient->gradient && material->gradient->detail, "Gradient map: parsed");
    const auto &map = *material->gradient;
    require(!material->texture->pixels.srgb && material->texture->hash == 0x91,
            "Gradient map: the albedo is not read as stored");
    require(map.gradient->pixels.srgb && !map.detail->pixels.srgb, "Gradient map: texture encodings");
    require(material->compare == 7 && !material->translucent && !material->drawAlpha,
            "Gradient map: the material is not opaque");
    require(map.gradientSampler->texture == map.gradient && map.gradientSampler->filter == 1 &&
                map.gradientSampler->wrapU == 0 && map.gradientSampler->wrapV == 0,
            "Gradient map: gradient sampler");
    require(map.detailSampler->texture == map.detail && map.detailSampler->wrapU == 1, "Gradient map: detail sampler");
    // The burn is read as an albedo texture is (sRGB-decoded), with the
    // material's filter, repeating.
    require(map.burn && map.burn->hash == 0x96 && map.burn->pixels.srgb && map.burnStrength == .25f,
            "Gradient map: burn");
    require(map.burnSampler && map.burnSampler->texture == map.burn && map.burnSampler->filter == 1 &&
                map.burnSampler->wrapU == 1 && map.burnSampler->wrapV == 1,
            "Gradient map: burn sampler");
    require(map.skinRow == 3 && map.clothRow == 17 && map.spriteOffset[0] == .5f && map.detailU[0] == 4 &&
                map.detailV[1] == 4 && map.bloodColor[0] == .15f && map.bloodRange[1] == .9f,
            "Gradient map: parameters");
    require((scene::materialDecode(*material).flags & scene::MaterialDecode::gradientMap) != 0,
            "Gradient map: decode flag");
    // The same description keeps the material; a new parameter replaces it.
    r.createMaterial(m, handle);
    require(drawn(r, quad(r, 0x95, handle)) == material, "Gradient map: an equal material was replaced");
    g.bloodRange[0] = .2f;
    r.createMaterial(m, handle);
    require(drawn(r, quad(r, 0x95, handle)) != material, "Gradient map: a change kept the material");
    const auto bloodier = drawn(r, quad(r, 0x95, handle));
    g.burnStrength = .5f;
    r.createMaterial(m, handle);
    const auto burning = drawn(r, quad(r, 0x95, handle));
    require(burning != bloodier && burning->gradient->burnStrength == .5f,
            "Gradient map: a burn change kept the material");
    // Without a burn texture: none (its strength still validated).
    g.burnTexture = name("");
    r.createMaterial(m, handle);
    require(!drawn(r, quad(r, 0x95, handle))->gradient->burn && !drawn(r, quad(r, 0x95, handle))->gradient->burnSampler,
            "Gradient map: empty burn");
    g.burnTexture = nullptr;
    r.createMaterial(m, handle);
    require(!drawn(r, quad(r, 0x95, handle))->gradient->burn, "Gradient map: no burn");
    // Below opacity 1 it is blended as any opaque material with that opacity.
    o.opacityConstant = .5f;
    r.createMaterial(m, handle);
    {
      const auto faded = drawn(r, quad(r, 0x95, handle));
      require(faded->gradient && faded->translucent && faded->tint[3] == .5f && faded->compare == 7 &&
                  !faded->drawAlpha,
              "Gradient map: a fading material");
      require(r.draws().back().blend.enabled, "Gradient map: a fading material is not blended");
    }
    o.opacityConstant = 1;
    // Without a detail texture: none.
    g.detailTexture = nullptr;
    r.createMaterial(m, handle);
    require(!drawn(r, quad(r, 0x95, handle))->gradient->detail, "Gradient map: empty detail");
    // Invalid descriptions.
    auto invalid = [&](auto &&change) {
      auto saved = g;
      auto savedOpaque = o;
      change();
      rejected([&] { r.createMaterial(m, handle); });
      g = saved;
      o = savedOpaque;
      o.pNext = &g;
    };
    invalid([&] { g.gradientTexture = nullptr; });
    invalid([&] { g.gradientTexture = name("0x99"); });
    invalid([&] { g.bloodRange[0] = g.bloodRange[1]; });
    invalid([&] { g.bloodColor.y = 1.5f; });
    invalid([&] { g.skinRow = std::numeric_limits<float>::quiet_NaN(); });
    invalid([&] { g.detailU[1] = 1e6f; });
    invalid([&] { g.burnStrength = -.25f; });
    invalid([&] { g.burnStrength = 1.5f; });
    invalid([&] { g.burnStrength = std::numeric_limits<float>::infinity(); });
    invalid([&] { g.burnTexture = nullptr, g.burnStrength = std::numeric_limits<float>::quiet_NaN(); });
    invalid([&] { o.opacityConstant = 1.5f; });
    invalid([&] { o.thinFilmThickness_hasvalue = 1; });
    remixapi_MaterialInfoTranslucentEXT t{};
    t.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    t.pNext = &g;
    m.pNext = &t;
    rejected([&] { r.createMaterial(m, handle); });
    m.pNext = &o;
    r.createMaterial(m, handle);
  }
  // remixapi_InstanceInfoWoundCutEXT: validated, carried by every draw of
  // the instance with its resolved texture, and never static.
  void woundCut() {
    remix::NativeResources r;
    rgbaTexture(r, 0xa1, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    auto mesh = quad(r, 0xa2, material(r, 0xa3, 1, 1, 1));
    remixapi_InstanceInfoWoundCutEXT w{};
    w.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WOUND_CUT_EXT;
    w.cutTexture = name("0xa1");
    for (auto &e : w.ellipsoids) {
      e.center = {1e6f, 1e6f, 1e6f};
      e.axisX = {.1f, 0, 0};
      e.axisY = {0, .1f, 0};
      e.axisZ = {0, 0, .1f};
    }
    w.ellipsoids[1].center = {0, 0, 1};
    w.mappingScale = 7;
    w.secondBlend = .5f;
    for (int i = 0; i < 4; ++i) {
      w.projectionScale[i] = .5f;
      w.projectionBias[i] = .5f;
      w.cutScaleBias[0][i] = w.cutScaleBias[1][i] = i < 2 ? .5f : 0.f;
    }
    w.cutScaleBias[1][2] = .5f;
    w.threshold = .95f;
    remixapi_InstanceIdentityEXT identity{};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.pNext = &w;
    identity.instanceId = 7;
    identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    auto info = instance(mesh);
    info.pNext = &identity;
    r.drawInstance(info);
    require(r.draws().size() == 1 && r.draws()[0].wound, "Wound cut: not carried by the draw");
    const auto &draw = r.draws()[0];
    const auto &wound = *draw.wound;
    require(draw.classification == REMIXAPI_INSTANCE_DYNAMIC_EXT, "Wound cut: a wounded instance stayed static");
    require(wound.texture && wound.texture->hash == 0xa1 && !wound.texture->pixels.srgb,
            "Wound cut: the cut texture is not read as stored");
    require(wound.sampler && wound.sampler->texture == wound.texture && wound.sampler->filter == 1 &&
                wound.sampler->wrapU == 3 && wound.sampler->wrapV == 3,
            "Wound cut: sampler");
    require(wound.ellipsoids[1][0][2] == 1 && wound.ellipsoids[0][1][0] == .1f && wound.mappingScale == 7 &&
                wound.secondBlend == .5f && wound.threshold == .95f && wound.cutScaleBias[1][2] == .5f &&
                wound.projectionBias[3] == .5f,
            "Wound cut: parameters");
    // Every frame finds the same sampler material (backends keep descriptors by it).
    const auto sampler = wound.sampler;
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws()[0].wound->sampler == sampler, "Wound cut: a new sampler material every frame");
    // Retained: the same, and it does not settle into the static set.
    const uint64_t retained = r.createRetained(info);
    r.finishFrame();
    r.drawRetained(nullptr);
    require(r.draws().size() == 1 && r.draws()[0].wound && r.draws()[0].wound->sampler == sampler &&
                r.draws()[0].classification == REMIXAPI_INSTANCE_DYNAMIC_EXT,
            "Wound cut: retained instance");
    r.destroyRetained(&retained, 1);
    // Invalid descriptions.
    auto invalid = [&](auto &&change) {
      auto saved = w;
      change();
      r.finishFrame();
      rejected([&] { r.drawInstance(info); });
      w = saved;
    };
    invalid([&] { w.mappingScale = 0; });
    invalid([&] { w.mappingScale = -1; });
    invalid([&] { w.cutTexture = nullptr; });
    invalid([&] { w.cutTexture = name(""); });
    invalid([&] { w.cutTexture = name("0xa9"); });
    invalid([&] { w.threshold = std::numeric_limits<float>::infinity(); });
    invalid([&] { w.ellipsoids[1].axisY.z = std::numeric_limits<float>::quiet_NaN(); });
    invalid([&] { w.cutScaleBias[1][3] = std::numeric_limits<float>::quiet_NaN(); });
    // Not a scene instance: a wireframe overlay ignores it.
    remixapi_InstanceInfoWireframeEXT wire{};
    wire.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WIREFRAME_EXT;
    wire.pNext = &w;
    info.pNext = &wire;
    r.finishFrame();
    r.drawInstance(info);
    require(r.draws().size() == 1 && !r.draws()[0].wound, "Wound cut: a wireframe overlay was cut");
  }

  // remixapi_MaterialOpenPbrEXT: OpenPBR's parameters on an opaque material.
  void openPbr() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialOpenPbrEXT open{};
    open.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_OPENPBR_EXT;
    open.pNext = &opaque;
    open.baseWeight = .5f;
    open.baseDiffuseRoughness = .25f;
    open.specularWeight = 2;
    open.specularColor = {1, .5f, 0};
    open.specularIor = 1.5f;
    open.coatWeight = 1;
    open.coatColor = {1, 0, 0};
    open.coatRoughness = .1f;
    open.coatIor = 1.6f;
    open.coatDarkening = 1;
    open.fuzzWeight = .75f;
    open.fuzzColor = {0, 0, 1};
    open.fuzzRoughness = .5f;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &open;
    info.hash = 0xc0;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    const auto material = drawn(r, quad(r, 0xc0, handle));
    const auto &p = material->openPbr;
    require(material->pbr && p.enabled && p.baseWeight == .5f && p.diffuseRoughness == .25f && p.specularWeight == 2 &&
                p.specularColor[1] == .5f && p.coatWeight == 1 && p.coatColor[0] == 1 && p.coatColor[1] == 0 &&
                p.coatRoughness == .1f && p.coatIor == 1.6f && p.fuzzWeight == .75f && p.fuzzColor[2] == 1 &&
                p.fuzzRoughness == .5f && !p.weightTexture && !p.tintTexture,
            "OpenPBR: the parameters are the material's, which shades as PBR");
    // Without it a material has none.
    info.pNext = &opaque;
    r.createMaterial(info, handle);
    require(!drawn(r, quad(r, 0xc1, handle))->openPbr.enabled, "OpenPBR: a material without the struct");
    info.pNext = &open;
    const auto invalid = [&](auto change) {
      const auto saved = open;
      change();
      rejected([&] { r.createMaterial(info, handle); });
      open = saved;
    };
    invalid([&] { open.baseWeight = 1.5f; });
    invalid([&] { open.specularIor = .5f; });
    invalid([&] { open.specularWeight = -1; });
    invalid([&] { open.coatIor = 4; });
    invalid([&] { open.coatColor.y = 2; });
    invalid([&] { open.fuzzRoughness = std::numeric_limits<float>::quiet_NaN(); });
    invalid([&] { open.specularRoughnessAnisotropy = -.1f; });
    invalid([&] { open.coatRoughnessAnisotropy = 2; });
    invalid([&] { open.tangentRotation = -1; });
    invalid([&] { open.transmissionWeight = 2; });
    invalid([&] { open.transmissionDispersionAbbeNumber = -1; });
    invalid([&] { open.coatTangentRotation = 2; });
    invalid([&] { open.transmissionScatterAnisotropy = -2; });
    // Not with PBR shading switched off.
    remixapi_MaterialInfoPbrEXT pbr{};
    pbr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PBR_EXT;
    pbr.pNext = &opaque;
    open.pNext = &pbr;
    rejected([&] { r.createMaterial(info, handle); });
    pbr.enabled = 1;
    r.createMaterial(info, handle);
    remixapi_MaterialInfoTranslucentEXT translucent{};
    translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    translucent.refractiveIndex = 1.5f;
    translucent.transmittanceColor = {1, 1, 1};
    translucent.transmittanceMeasurementDistance = 1;
    // On a translucent material: a glass's coat, fuzz and transmission.
    open.pNext = &translucent;
    open.transmissionWeight = .5f;
    open.baseColor = {.25f, .5f, .75f};
    open.transmissionScatter = {.5f, 0, 0};
    open.transmissionDispersionScale = 1;
    info.pNext = &open;
    r.createMaterial(info, handle);
    const auto glass = drawn(r, quad(r, 0xc2, handle));
    require(glass->transmission && glass->openPbr.enabled && glass->openPbr.transmissionWeight == .5f &&
                glass->openPbr.baseColor[2] == .75f && glass->openPbr.scatter[0] == .5f &&
                glass->openPbr.dispersionScale == 1 && glass->openPbr.dispersionAbbe == 20 &&
                glass->openPbr.coatWeight == 1,
            "OpenPBR: a glass's layers and transmission");
    // A glass's subsurface: of its share that does not transmit.
    remixapi_MaterialInfoOpaqueSubsurfaceEXT under{};
    under.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT;
    under.pNext = &translucent;
    under.subsurfaceDiffusionProfile = 1;
    under.subsurfaceRadius = {1, 1, 1};
    under.subsurfaceRadiusScale = 1;
    under.subsurfaceTransmittanceColor = {1, 1, 1};
    open.pNext = &under;
    open.transmissionScatterAnisotropy = .5f;
    r.createMaterial(info, handle);
    const auto scattering = drawn(r, quad(r, 0xc3, handle));
    require(scattering->openPbr.enabled && scattering->subsurface.weight > 0 &&
                scattering->openPbr.scatterAnisotropy == .5f,
            "OpenPBR: a glass's subsurface and scatter anisotropy");
    // On a glass without the layers it is not read.
    info.pNext = &under;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xc4, handle))->subsurface.weight == 0, "OpenPBR: a plain glass has no subsurface");
  }

  // Subsurface scattering: RTX Remix's controls, and OpenRemix's weight.
  void subsurface() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfoOpaqueSubsurfaceEXT sss{};
    sss.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT;
    sss.pNext = &opaque;
    sss.subsurfaceDiffusionProfile = 1;
    sss.subsurfaceRadius = {1, .4f, .2f};
    sss.subsurfaceRadiusScale = 22;
    sss.subsurfaceMaxSampleRadius = 16;
    sss.subsurfaceVolumetricAnisotropy = .5f;
    sss.subsurfaceTransmittanceColor = {1, 1, 1};
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &sss;
    info.hash = 0xb0;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    auto made = drawn(r, quad(r, 0xb1, handle));
    require(made->subsurface.weight == 1 && made->subsurface.diffusionProfile && made->subsurface.radius[1] == .4f &&
                made->subsurface.radiusScale == 22 && made->subsurface.anisotropy == .5f && made->pbr,
            "A diffusion profile, PBR shading");
    require(made->subsurface.maxSampleRadius == 1, "RTX Remix's largest sample radius is at most a metre");
    // A zero there would silently turn the profile off in RTX Remix.
    sss.subsurfaceMaxSampleRadius = 0;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb2, handle))->subsurface.weight == 1 &&
                drawn(r, quad(r, 0xb2, handle))->subsurface.maxSampleRadius == 1,
            "No largest sample radius is no limit");
    // A zero-initialized colour is no colour under a profile.
    sss.subsurfaceTransmittanceColor = {0, 0, 0};
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb3, handle))->subsurface.transmittance[1] == 1,
            "A profile's unset colour keeps the albedo");
    sss.subsurfaceTransmittanceColor = {1, 1, 1};
    // OpenRemix's weight.
    remixapi_MaterialSubsurfaceWeightEXT weight{};
    weight.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_SUBSURFACE_WEIGHT_EXT;
    weight.pNext = &sss;
    weight.weight = .4f;
    info.pNext = &weight;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb4, handle))->subsurface.weight == .4f, "A changed weight replaces the material");
    weight.weight = 1.5f;
    rejected([&] { r.createMaterial(info, handle); });
    weight.weight = std::numeric_limits<float>::quiet_NaN();
    rejected([&] { r.createMaterial(info, handle); });
    info.pNext = &sss;
    sss.subsurfaceRadius.x = std::numeric_limits<float>::quiet_NaN();
    rejected([&] { r.createMaterial(info, handle); });
    // Nothing scatters: no radius, no map.
    sss.subsurfaceRadius = {0, 0, 0};
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb5, handle))->subsurface.weight == 0, "A profile with no radius scatters nothing");
    // Thin opaque: no profile, a measurement distance.
    sss.subsurfaceDiffusionProfile = 0;
    sss.subsurfaceRadius = {1, 1, 1};
    sss.subsurfaceMeasurementDistance = .5f;
    sss.subsurfaceTransmittanceColor = {.6f, 1, .3f};
    sss.subsurfaceSingleScatteringAlbedo = {.8f, .9f, .5f};
    r.createMaterial(info, handle);
    made = drawn(r, quad(r, 0xb6, handle));
    require(made->subsurface.weight == 1 && !made->subsurface.diffusionProfile &&
                made->subsurface.measurementDistance == .5f && made->subsurface.transmittance[2] == .3f &&
                made->subsurface.singleScatteringAlbedo[1] == .9f,
            "Thin opaque");
    sss.subsurfaceMeasurementDistance = 0;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb7, handle))->subsurface.weight == 0, "Neither kind, no subsurface");
    // A profile keeps no thin opaque distance.
    sss.subsurfaceDiffusionProfile = 1;
    sss.subsurfaceMeasurementDistance = 3;
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xb8, handle))->subsurface.measurementDistance == 0, "A profile has no thickness");
    // Under a profile, a transmittance map that is the albedo map reads as the albedo.
    rgbaTexture(r, 0xb9, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    rgbaTexture(r, 0xba, REMIXAPI_FORMAT_R8G8B8A8_SRGB);
    info.albedoTexture = name("0xb9");
    sss.subsurfaceTransmittanceTexture = name("0xb9");
    r.createMaterial(info, handle);
    require(!drawn(r, quad(r, 0xbb, handle))->subsurface.transmittanceTexture,
            "The albedo map as the transmittance map");
    sss.subsurfaceTransmittanceTexture = name("0xba");
    r.createMaterial(info, handle);
    require(drawn(r, quad(r, 0xbc, handle))->subsurface.transmittanceTexture != nullptr,
            "A transmittance map of its own");
  }
} // namespace

// A dynamic texture with generated mips: an update makes each level again
// only where it reads the changed texels, and the region stays level 0's.
void scopedMipUpdate() {
    remix::NativeResources r;
    remixapi_TextureInfoGenerateMipsEXT mips{};
    mips.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT;
    mips.generate = 1;
    remixapi_TextureInfoDynamicEXT dynamic{};
    dynamic.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT;
    dynamic.pNext = &mips;
    dynamic.dynamic = 1;
    std::vector<uint8_t> black(4 * 4 * 4, 0);
    for (size_t i = 3; i < black.size(); i += 4)
      black[i] = 255;
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.pNext = &dynamic;
    info.hash = 0x81;
    info.format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
    info.width = info.height = 4;
    info.depth = info.mipLevels = 1;
    info.data = black.data();
    info.dataSize = black.size();
    remixapi_TextureHandle handle{};
    r.createTexture(info, handle);
    remixapi_MaterialInfoOpaqueEXT o{};
    o.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    o.albedoConstant = {1, 1, 1};
    o.opacityConstant = 1;
    o.alphaTestType = 7;
    remixapi_MaterialInfo m{};
    m.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    m.pNext = &o;
    m.hash = 0x82;
#ifdef _WIN32
    m.albedoTexture = L"0x81";
#else
    m.albedoTexture = "0x81";
#endif
    remixapi_MaterialHandle mh{};
    r.createMaterial(m, mh);
    const auto t = drawn(r, quad(r, 0x83, mh))->texture;
    require(t->pixels.mips.size() == 3, "Scoped mips: chain");
    const uint8_t white[4] = {255, 255, 255, 255};
    r.updateTexture(handle, 0, 0, 1, 1, REMIXAPI_FORMAT_R8G8B8A8_UNORM, white, 4);
    std::lock_guard lock(t->updates->lock);
    const auto &p = t->pixels;
    const auto &u = *t->updates;
    require(u.dirty[0] == 0 && u.dirty[1] == 0 && u.dirty[2] == 1 && u.dirty[3] == 1, "Scoped mips: level 0 region");
    require(p.mips[1][0] == 64 && p.mips[1][4] == 0 && p.mips[1][12] == 0, "Scoped mips: level 1 texels");
    require(p.mips[2][0] == 16, "Scoped mips: level 2 texel");
}

// A float dynamic texture (an HDR sky): RGBA32F texels updated from halves.
void floatDynamicTexture() {
    remix::NativeResources r;
    remixapi_TextureInfoDynamicEXT dynamic{};
    dynamic.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT;
    dynamic.dynamic = 1;
    const float bright[8] = {4, 0.5f, 0, 1, 4, 0.5f, 0, 1};
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.pNext = &dynamic;
    info.hash = 0x71;
    info.format = REMIXAPI_FORMAT_R32G32B32A32_SFLOAT_EXT;
    info.width = 2;
    info.height = 1;
    info.depth = info.mipLevels = 1;
    info.data = bright;
    info.dataSize = sizeof(bright);
    remixapi_TextureHandle handle{};
    r.createTexture(info, handle);
    remixapi_MaterialInfoOpaqueEXT o{};
    o.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    o.albedoConstant = {1, 1, 1};
    o.opacityConstant = 1;
    o.alphaTestType = 7;
    remixapi_MaterialInfo m{};
    m.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    m.pNext = &o;
    m.hash = 0x72;
#ifdef _WIN32
    m.albedoTexture = L"0x71";
#else
    m.albedoTexture = "0x71";
#endif
    remixapi_MaterialHandle mh{};
    r.createMaterial(m, mh);
    const auto t = drawn(r, quad(r, 0x73, mh))->texture;
  require(t->dynamic && t->pixels.hdrMips.size() == 1 && t->pixels.hdrMips[0][0] == 4 && t->pixels.mips[0][0] == 255 &&
              t->pixels.mips[0][1] == 127,
            "Float dynamic texture");
    // The second texel turns to (0.25, 2, 0, 1) in halves.
    const uint16_t halves[4] = {0x3400, 0x4000, 0x0000, 0x3c00};
    r.updateTexture(handle, 1, 0, 1, 1, REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT, halves, 8);
    {
      std::lock_guard lock(t->updates->lock);
      const auto &u = *t->updates;
      require(u.revision == 1 && u.dirty[0] == 1 && u.dirty[2] == 2 && t->pixels.hdrMips[0][4] == .25f &&
                  t->pixels.hdrMips[0][5] == 2 && t->pixels.hdrMips[0][0] == 4 && t->pixels.mips[0][5] == 255,
              "Float update");
    }
    // An 8-bit update of a float texture, and a float one of an 8-bit texture: rejected.
    const uint8_t texel[4] = {1, 2, 3, 4};
    rejected([&] { r.updateTexture(handle, 0, 0, 1, 1, REMIXAPI_FORMAT_R8G8B8A8_UNORM, texel, 4); });
    info.hash = 0x74;
    info.format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
    info.data = texel;
    info.dataSize = sizeof(texel);
    info.width = 1;
    remixapi_TextureHandle plain{};
    r.createTexture(info, plain);
    rejected([&] { r.updateTexture(plain, 0, 0, 1, 1, REMIXAPI_FORMAT_R16G16B16A16_SFLOAT_EXT, halves, 8); });
}

namespace {
  // A material with its own alpha state sets its blend type (AperturePBR's
  // blend_type, remixapi_MaterialInfoOpaqueEXT::blendType_value): its blend
  // factors replace the draw call's, so an RTX Remix mod's or the toolkit's
  // additive, multiplicative or inverted blending reaches the renderer.
  void materialBlendType() {
    remix::NativeResources r;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1}; opaque.opacityConstant = 1; opaque.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; info.pNext = &opaque;
    uint64_t hash = 0x6100;
    auto blendOf = [&](remixapi_InstanceInfoBlendEXT *state = nullptr) {
      info.hash = ++hash;
      remixapi_MaterialHandle handle;
      r.createMaterial(info, handle);
      auto drawInfo = instance(quad(r, ++hash, handle));
      drawInfo.pNext = state;
      r.drawInstance(drawInfo);
      return r.draws().back().blend;
    };
    opaque.useDrawCallAlphaState = 0; opaque.blendType_hasvalue = 1; opaque.blendType_value = 6;
    auto blend = blendOf();
    require(blend.enabled && blend.src == 1 && blend.dst == 1, "Emissive blends ONE, ONE: additive, traced as light");
    opaque.blendType_value = 1;
    blend = blendOf();
    require(blend.enabled && blend.src == 6 && blend.dst == 1, "Alpha emissive blends SRC_ALPHA, ONE");
    opaque.blendType_value = 0; opaque.invertedBlend = 1;
    blend = blendOf();
    require(blend.enabled && blend.src == 7 && blend.dst == 6, "Inverted alpha swaps the source term for its complement");
    opaque.invertedBlend = 0; opaque.blendType_value = 7;
    blend = blendOf();
    require(blend.src == 4 && blend.dst == 0, "Multiplicative blends DST_COLOR, ZERO");
    // The draw call's blending, alpha untouched, behind a material blend.
    remixapi_InstanceInfoBlendEXT drawBlend{};
    drawBlend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    drawBlend.alphaTestCompareOp = 7; drawBlend.alphaBlendEnabled = 1;
    drawBlend.srcColorBlendFactor = 6; drawBlend.dstColorBlendFactor = 7; drawBlend.colorBlendOp = 0;
    drawBlend.srcAlphaBlendFactor = 1; drawBlend.dstAlphaBlendFactor = 1; drawBlend.alphaBlendOp = 0; drawBlend.writeMask = 15;
    opaque.blendType_value = 6;
    blend = blendOf(&drawBlend);
    require(blend.src == 1 && blend.dst == 1 && blend.srcAlpha == 1 && blend.dstAlpha == 1,
            "A material's blend type replaces the draw call's colour blend, keeping its alpha factors");
    // The draw call's own alpha state keeps its blending; so does a material without a blend type.
    opaque.useDrawCallAlphaState = 1;
    blend = blendOf(&drawBlend);
    require(blend.src == 6 && blend.dst == 7, "With the draw call's alpha state, its blending stays");
    blend = blendOf();
    require(!blend.enabled, "With the draw call's alpha state, the material's blend type is ignored");
    opaque.useDrawCallAlphaState = 0; opaque.blendType_hasvalue = 0;
    blend = blendOf(&drawBlend);
    require(blend.enabled && blend.src == 6 && blend.dst == 7, "Without a blend type, the draw call's blending stays");
    opaque.blendType_hasvalue = 1; opaque.blendType_value = 11;
    rejected([&] { blendOf(); });
    opaque.blendType_value = -1;
    rejected([&] { blendOf(); });
    // Every type has the factors its translation in dxvk-remix reads back as.
    const std::array<std::array<uint32_t, 2>, 11> plain = {{{6, 7}, {6, 1}, {1, 6}, {2, 3}, {2, 1}, {1, 2}, {1, 1}, {4, 0}, {4, 2}, {1, 6}, {1, 2}}};
    for (uint32_t type = 0; type < 11; ++type)
      require(scene::blendTypeFactors(type, false) == plain[type], "Blend type factors match RTX Remix's");
  }
  // RTX Remix's height map and depths (SCCR displacement): read as data,
  // depths made positive and finite, and only opaque materials without
  // other UV effects are displaced.
  void displacement() {
    remix::NativeResources r;
    uint8_t pixel[] = {200, 0, 0, 255};
    remixapi_TextureInfo texture{};
    texture.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    texture.hash = 0xa0;
    texture.format = REMIXAPI_FORMAT_R8G8B8A8_SRGB;
    texture.width = texture.height = texture.depth = texture.mipLevels = 1;
    texture.data = pixel;
    texture.dataSize = 4;
    remixapi_TextureHandle th;
    r.createTexture(texture, th);
    const auto path = std::filesystem::path("0xa0");
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    opaque.heightTexture = path.c_str();
    opaque.displaceIn = -.05f;
    opaque.displaceOut = .02f;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0xa1;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    require(!drawn(r, quad(r, 0xb0, handle))->reliefField, "Without rtx.displacement.mode there is no field");
    scene::relief::Settings relief;
    relief.enabled = true;
    relief.diskCache = false;
    r.setReliefSettings(relief);
    r.finishFrame();
    auto m = drawn(r, quad(r, 0xa2, handle));
    require(m->heightTexture && m->reliefField && m->reliefCones && !m->heightTexture->pixels.srgb &&
                m->displaceIn == .05f && m->displaceOut == .02f && scene::displacedMaterial(*m),
            "A height map is read as data, with the depth below the surface made positive");
    const auto fingerprint = scene::TemporalHistory::materialSignature(r.draws().back());
    opaque.displaceOut = .03f;
    r.createMaterial(info, handle);
    r.finishFrame();
    m = drawn(r, quad(r, 0xa3, handle));
    require(m->displaceOut == .03f && scene::TemporalHistory::materialSignature(r.draws().back()) != fingerprint,
            "A changed depth replaces the material");
    opaque.displaceIn = opaque.displaceOut = 0;
    info.hash = 0xa4;
    r.createMaterial(info, handle);
    m = drawn(r, quad(r, 0xa5, handle));
    require(!m->heightTexture && !scene::displacedMaterial(*m), "Without a depth, the height map is not loaded");
    opaque.displaceIn = std::numeric_limits<float>::quiet_NaN();
    opaque.displaceOut = std::numeric_limits<float>::infinity();
    info.hash = 0xa6;
    r.createMaterial(info, handle);
    m = drawn(r, quad(r, 0xa7, handle));
    require(m->displaceIn == 0 && m->displaceOut == 0 && !scene::displacedMaterial(*m),
            "Depths that are not finite displace nothing");
    opaque.displaceIn = .05f;
    opaque.displaceOut = 0;
    opaque.opacityConstant = .5f;
    info.hash = 0xa8;
    r.createMaterial(info, handle);
    m = drawn(r, quad(r, 0xa9, handle));
    require(m->heightTexture && !scene::displacedMaterial(*m), "A blended material keeps its flat surface");
    // A partial mod authoring only displacement takes the mod's height.
    opaque.opacityConstant = 1;
    info.hash = 0xaa;
    remixapi_MaterialHandle displacedMod, game;
    r.createMaterial(info, displacedMod);
    opaque.displaceIn = 0;
    opaque.heightTexture = nullptr;
    info.hash = 0xab;
    r.createMaterial(info, game);
    r.addModMaterial(0xab, displacedMod, scene::ModParts::displacement);
    r.finishFrame();
    m = drawn(r, quad(r, 0xac, game));
    require(m->heightTexture && m->displaceIn == .05f && scene::displacedMaterial(*m),
            "A partial mod authoring displacement brings its height map");
  }
  // remixapi_MaterialHexTilingEXT: kept, on water too, and refused out of range.
  void hexTiling() {
    remix::NativeResources r;
    remixapi_MaterialHexTilingEXT hex{};
    hex.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_HEX_TILING_EXT;
    hex.cellSize = .5f;
    hex.blendSharpness = 16;
    hex.heightInfluence = 32;
    hex.rotate = 1;
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.pNext = &hex;
    opaque.albedoConstant = {1, 1, 1};
    opaque.opacityConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = 0xb1;
    info.wrapModeU = info.wrapModeV = 1;
    remixapi_MaterialHandle handle;
    r.createMaterial(info, handle);
    auto m = drawn(r, quad(r, 0xb2, handle));
    require(m->hexTiling == scene::Material::HexTiling{.5f, 16, 32, true}, "Hex tiling reaches the material");
    remixapi_MaterialInfoTranslucentEXT water{};
    water.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    water.pNext = &hex;
    water.refractiveIndex = 1.33f;
    water.transmittanceColor = {.5f, .7f, .8f};
    water.transmittanceMeasurementDistance = 10;
    info.pNext = &water;
    info.hash = 0xb3;
    r.createMaterial(info, handle);
    m = drawn(r, quad(r, 0xb4, handle));
    require(m->transmission && m->hexTiling.cellSize == .5f, "Hex tiling on a translucent body");
    for (float *value : {&hex.cellSize, &hex.blendSharpness, &hex.heightInfluence}) {
      const float before = *value;
      *value = 100;
      bool refused = false;
      try {
        info.hash++;
        r.createMaterial(info, handle);
      } catch (...) {
        refused = true;
      }
      require(refused, "Hex tiling out of range is refused");
      *value = before;
    }
  }
} // namespace

int main() {
  reflectionBinding();
  replacementKeys();
  materialOverride();
  dynamicTexture();
  floatDynamicTexture();
  scopedMipUpdate();
  pbrRemap();
  iridescence();
  paintFinish();
  partialMod();
  gradientMap();
  woundCut();
  subsurface();
  openPbr();
  materialBlendType();
  displacement();
  hexTiling();
  std::puts("Instance material and dynamic textures passed");
  return 0;
}
