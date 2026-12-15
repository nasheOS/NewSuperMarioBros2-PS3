#include "../../../Source/runtime/frontend/frontend.h"
#include "../include/frontend_ps3.h"
#include "../include/gpu_ps3.h"
#include "../include/audio_ps3.h"
#include "../../../Source/runtime/core/os.h"
#include "../../../Source/runtime/core/log.h"
#include <string.h>
#include <algorithm>

namespace frontend {
namespace {
os::Mutex g_lock;
std::vector<uint32_t> g_screen[2];
Input g_input;
uint32_t g_frame[1280 * 720];
bool g_have[2] = {false, false};
void blit_scale(const std::vector<uint32_t> &src, int sw, int sh, int *unused, int dx, int dy, int dw, int dh) {
    (void)unused;
    if (src.size() < (size_t)(sw * sh)) return;
    for (int y = 0; y < dh; ++y) {
        int sy = y * sh / dh;
        for (int x = 0; x < dw; ++x) {
            int sx = x * sw / dw;
            g_frame[(dy + y) * 1280 + dx + x] = src[sy * sw + sx];
        }
    }
}
}
void init() {
    g_screen[0].assign(TOP_WIDTH * SCREEN_HEIGHT, 0);
    g_screen[1].assign(BOTTOM_WIDTH * SCREEN_HEIGHT, 0);
    LOG("frontend PS3: init pad...");
    if (!ps3frontend::init()) fatal("frontend PS3: cellPadInit falhou");
    LOG("frontend PS3: init audio...");
    if (!ps3audio::init()) LOG("frontend PS3: audio indisponivel; continuando sem som");
    LOG("frontend PS3: init RSX/scanout...");
    if (!ps3gpu::init(1280, 720)) fatal("frontend PS3: inicializacao RSX/scanout falhou");
    LOG("frontend PS3: init completa");
}
Input input() {
    ps3frontend::Input p = ps3frontend::poll_input(); Input out;
    out.buttons = p.buttons; out.circle_x = p.circle_x; out.circle_y = p.circle_y;
    out.touching = p.touching; out.touch_x = p.touch_x; out.touch_y = p.touch_y;
    return out;
}
void present(int screen, const uint32_t *argb, int width, int height) {
    if (screen < 0 || screen > 1 || !argb || height != SCREEN_HEIGHT) return;
    os::Lock lk(g_lock);
    int expected = screen == 0 ? TOP_WIDTH : BOTTOM_WIDTH;
    if (width != expected) return;
    g_screen[screen].assign(argb, argb + (size_t)width * height); g_have[screen] = true;
}
void present_gpu(int screen, uint32_t id, uint32_t row0, int width) { (void)screen; (void)id; (void)row0; (void)width; }
void vblank_done() {}
void play_audio(const int16_t *samples, int frames) { ps3audio::submit_s16_stereo_32728(samples, frames); }
NORETURN void run_loop() {
    for (;;) {
        ps3frontend::Input p = ps3frontend::poll_input();
        { os::Lock lk(g_lock); g_input.buttons=p.buttons; g_input.circle_x=p.circle_x; g_input.circle_y=p.circle_y;
          g_input.touching=p.touching; g_input.touch_x=p.touch_x; g_input.touch_y=p.touch_y;
          memset(g_frame, 0, sizeof(g_frame));
          // Dual-screen layout: top screen 800x480 on the left; touch screen 480x360 on the right.
          blit_scale(g_screen[0], TOP_WIDTH, SCREEN_HEIGHT, 0, 0, 120, 800, 480);
          blit_scale(g_screen[1], BOTTOM_WIDTH, SCREEN_HEIGHT, 0, 800, 180, 480, 360);
        }
        ps3gpu::present_argb(g_frame, 1280, 720, 1280 * 4);
        os::sleep_ms(8);
    }
}
}
