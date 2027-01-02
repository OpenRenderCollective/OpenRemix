#include "pathtrace/lean_policy.h"
#include <cstdio>
#include <cstdlib>

using remix::trace::LeanPolicy;
namespace {
  constexpr uint32_t paint = 1, subsurface = 2, displacement = 4, all = 7;
  void expect(bool value, const char *what) {
    if (!value) {
      std::fprintf(stderr, "%s\n", what);
      std::exit(1);
    }
  }
  uint32_t run(LeanPolicy &p, uint32_t absent, uint32_t frames, uint32_t mode = LeanPolicy::Once, uint32_t off = 0) {
    uint32_t result = 0;
    for (uint32_t i = 0; i < frames; ++i)
      result = p.update(absent | off, off, subsurface, all, mode);
    return result;
  }
} // namespace
int main() {
  constexpr uint32_t settle = LeanPolicy::settleFrames;
  {
    LeanPolicy p;
    expect(run(p, displacement | subsurface, 100) == 0, "a choice before the scene settled");
    expect(run(p, subsurface, settle + 1) == 0, "a set of variants for subsurface scattering alone");
    expect(run(p, displacement | subsurface, 2 * settle) == 0, "a new choice after a feature left");
  }
  {
    LeanPolicy p;
    expect(run(p, displacement | subsurface, settle + 1) == (displacement | subsurface), "no choice once settled");
    expect(run(p, displacement, 1) == 0, "a feature that came later is compiled out");
    expect(run(p, displacement | subsurface, 2 * settle) == 0, "a second choice in one session");
  }
  {
    LeanPolicy p;
    expect(run(p, paint, 1, LeanPolicy::Never, subsurface) == subsurface,
           "never: other than what the settings leave out");
    expect(run(p, paint, 1, LeanPolicy::EveryScene) == paint, "every scene: other than the scene's");
    expect(run(p, 0, settle + 1, LeanPolicy::Once, subsurface | displacement) == (subsurface | displacement),
           "once: other than what the settings leave out");
  }
  {
    // A choice made while a setting left a feature out does not outlive the setting.
    LeanPolicy p;
    expect(run(p, paint, settle + 1, LeanPolicy::Once, displacement) == (paint | displacement),
           "choice with a setting off");
    expect(run(p, paint, 1) == 0, "a setting turned on: its feature is compiled out");
  }
}
