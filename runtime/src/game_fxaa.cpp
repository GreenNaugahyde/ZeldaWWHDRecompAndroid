// Graphics > Picture quality > Edge smoothing: the game's own FXAA (from upstream 211e1cbbf, #1056). The 3D layer's
// render step "FXAA" (step 12, hd_layer_3d) draws agl's FilterAA over the scene (0277C578: r3 the filter object, its
// draw at 0277AD60). On (the default) it is left as on the Wii U; off, it is neutralised: hard, sharper edges.
//
// Neutral: while the game draws it, the edge thresholds are raised far above any contrast (the draw divides them by
// EdgeThresholdScale, +4F8) and the sub-pixel blend (+524) is 0, so every pixel takes FXAA's early exit and keeps
// its colour. Both are put back afterwards. The pass still runs: the filter's own off switches (Enabled +4B8,
// strength +4C8) take the game's copy path instead, which on Vulkan copies the scene texture into itself.
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "runtime.h"

namespace gfx {
static std::atomic<bool> g_game_fxaa{[] { const char* e = getenv("WWHD_GAME_FXAA"); return !e || atoi(e) != 0; }()};
bool game_fxaa() { return g_game_fxaa.load(std::memory_order_relaxed); }
void set_game_fxaa(bool v) { g_game_fxaa = v; LOG("[gfx] the game's edge smoothing %s", v ? "on" : "off"); }
}  // namespace gfx

namespace {
constexpr uint32_t kEdgeThresholdScale = 0x4F8, kSubpixel = 0x524;
uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
}  // namespace

extern "C" void f_0277C578_orig(Cpu* c);
extern "C" void hook_0277C578(Cpu* c) {
    if (gfx::game_fxaa()) return f_0277C578_orig(c);
    const uint32_t fx = c->r[3];
    const uint32_t scale = ld32(fx + kEdgeThresholdScale), subpixel = ld32(fx + kSubpixel);
    st32(fx + kEdgeThresholdScale, bits(0.001f));  // thresholds x1000
    st32(fx + kSubpixel, bits(0.0f));
    f_0277C578_orig(c);
    st32(fx + kEdgeThresholdScale, scale);
    st32(fx + kSubpixel, subpixel);
}
