// The order host passes are replayed in (runtime/host_pass_order.h): the HUD's
// taken out of a list with both orders kept, and which draws share a render pass.
#include "runtime/host_pass_order.h"
#include <cstdio>
#include <cstdlib>

namespace {
  struct Pass {
    remixapi_HostPassEXT info{};
    std::vector<remixapi_HostPassSamplerEXT> samplers;
    bool srgbWrite = false, hud = false;
  };
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "FAIL: %s\n", message);
      std::exit(1);
    }
  }
  Pass draw(remixapi_HostTargetHandleEXT sampled) {
    Pass pass;
    pass.info.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
    pass.samplers = {{0, sampled, 1, 1, 1}};
    return pass;
  }
} // namespace

int main() {
  std::vector<Pass> passes(6);
  for (uint32_t i = 0; i < 6; ++i) {
    passes[i].info.indexCount = i;
    passes[i].hud = i == 1 || i == 2 || i == 5;
  }
  const auto isHud = [](const Pass &pass) { return pass.hud; };
  const auto hud = remix::takePasses(passes, isHud);
  require(hud.size() == 3 && hud[0].info.indexCount == 1 && hud[1].info.indexCount == 2 && hud[2].info.indexCount == 5,
          "The HUD's passes keep their order");
  require(passes.size() == 3 && passes[0].info.indexCount == 0 && passes[1].info.indexCount == 3 &&
              passes[2].info.indexCount == 4,
          "The others keep theirs");
  require(remix::takePasses(passes, isHud).empty() && passes.size() == 3, "Nothing left to take");

  const Pass open = draw(7);
  require(remix::sharesRenderPass(open, draw(8)), "Draws with other textures and blending share a render pass");
  Pass plain = draw(8);
  plain.samplers.clear();
  require(remix::sharesRenderPass(open, plain), "A draw without a texture joins");
  require(!remix::sharesRenderPass(open, draw(0)), "One that samples the frame needs what was drawn so far");
  Pass next = draw(8);
  next.info.target = 7;
  require(!remix::sharesRenderPass(open, next), "Another target");
  next = draw(8);
  next.info.depth = 4;
  require(!remix::sharesRenderPass(open, next), "Depth is another attachment");
  Pass tested = draw(7);
  tested.info.depth = 8 | REMIXAPI_HOST_DEPTH_WRITE_EXT;
  require(remix::sharesRenderPass(tested, next) && !remix::sharesRenderPass(tested, open), "Depth-tested draws join");
  next = draw(8);
  next.srgbWrite = true;
  require(!remix::sharesRenderPass(open, next), "Another view of the frame");
  for (const uint32_t kind : {REMIXAPI_HOST_PASS_COPY_EXT, REMIXAPI_HOST_PASS_CLEAR_EXT}) {
    next = draw(8);
    next.info.kind = kind;
    require(!remix::sharesRenderPass(open, next), "Copies and clears end the render pass");
  }
  return 0;
}
