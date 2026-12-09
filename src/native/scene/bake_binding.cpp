#include "scene/bake_scene.h"
#include <remix/remix_native_ext.h>

namespace remix::scene {
  namespace {
    bool sameBlend(const Blend &a, const Blend &b) {
      return a.enabled == b.enabled && a.src == b.src && a.dst == b.dst && a.op == b.op &&
             a.srcAlpha == b.srcAlpha && a.dstAlpha == b.dstAlpha && a.alphaOp == b.alphaOp &&
             a.mask == b.mask && a.colorOp == b.colorOp && a.color1 == b.color1 && a.color2 == b.color2 &&
             a.alphaOpTexture == b.alphaOpTexture && a.alpha1 == b.alpha1 && a.alpha2 == b.alpha2 &&
             a.factor == b.factor;
    }
    // One material across texture streaming: a USD mod's material is remade
    // whenever its texture levels stream in or out (its token stays), which
    // must not unbind its surfaces from their bake.
    bool sameMaterial(const std::shared_ptr<Material> &a, const std::shared_ptr<Material> &b) {
      return a == b || (a && b && a->streamUse && a->streamUse == b->streamUse);
    }
  } // namespace
  bool sameBakeReceiverBindings(const BakeScene &a, const BakeScene &b) {
    if (!a.receiverBindingHash || a.receiverBindingHash != b.receiverBindingHash ||
        a.bindings.size() != b.bindings.size() || a.draws.size() != b.draws.size() ||
        a.bindings.size() != a.draws.size()) return false;
    for (size_t i = 0; i < a.bindings.size(); ++i) {
      const auto surface = a.bindings[i].surface.lock();
      const auto material = a.bindings[i].material.lock();
      if (!surface || surface != b.bindings[i].surface.lock() ||
          !material || !sameMaterial(material, b.bindings[i].material.lock())) return false;
    }
    return true;
  }
  bool matchesBakeDraw(const BakeScene &scene, uint32_t index, const Draw &draw) {
    if (draw.classification != REMIXAPI_INSTANCE_STATIC_EXT || index >= scene.draws.size() ||
        index >= scene.bindings.size())
      return false;
    const auto &expected = scene.draws[index];
    const auto &binding = scene.bindings[index];
    return draw.instanceId == expected.instanceId && draw.instanceIndex == expected.instanceIndex &&
           draw.surfaceIndex == expected.surfaceIndex && draw.surface == binding.surface.lock() &&
           (scene.receiverOnly(index) || sameMaterial(draw.material, binding.material.lock())) && draw.model == expected.model &&
           draw.firstIndex == expected.firstIndex && draw.indexCount == expected.indexCount &&
           draw.vertexOffset == expected.vertexOffset && draw.doubleSided == expected.doubleSided &&
           draw.reflectionOnly == expected.reflectionOnly &&
           draw.ignoreAlpha == expected.ignoreAlpha && draw.terrain == expected.terrain &&
           draw.alphaOverride == expected.alphaOverride &&
           draw.compare == expected.compare && draw.reference == expected.reference &&
           sameBlend(draw.blend, expected.blend);
  }
} // namespace remix::scene
