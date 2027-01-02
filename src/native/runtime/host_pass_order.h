#pragma once
// The order host passes (runtime/host_passes.h) are replayed in, without a
// graphics API: which part of the frame a pass belongs to, and which draws
// share a render pass.
#include <remix/remix_native_ext.h>
#include <algorithm>
#include <vector>

namespace remix {
  // Moves the passes `which` names out of `passes`; both keep their order.
  template <typename Pass, typename Which> std::vector<Pass> takePasses(std::vector<Pass> &passes, Which which) {
    std::vector<Pass> taken;
    for (auto &pass : passes)
      if (which(pass))
        taken.push_back(std::move(pass));
    if (!taken.empty())
      std::erase_if(passes, which);
    return taken;
  }

  // Whether `next` draws on in the render pass that `open`, a draw on the
  // frame, left open: on the frame too, with the same attachments, and without
  // sampling the frame (which needs a copy of what is drawn so far). `samplers`
  // are the pass's own copies.
  template <typename Pass> bool sharesRenderPass(const Pass &open, const Pass &next) {
    return next.info.kind == REMIXAPI_HOST_PASS_DRAW_EXT && !next.info.target && !next.info.depth == !open.info.depth &&
           next.srgbWrite == open.srgbWrite &&
           std::none_of(next.samplers.begin(), next.samplers.end(), [](const auto &s) { return !s.target; });
  }
} // namespace remix
