// PS3 RSX scanout backend (SN Systems / SDK 4.75).
// This presents a CPU-produced ARGB framebuffer. It is NOT yet the PICA200 draw/shader backend.
#include "../include/gpu_ps3.h"
#include <cell/gcm.h>
#include <sysutil/sysutil_sysparam.h>  // SDK 475: CellVideoOut* vive aqui (no existe cell/video_out.h)
#include <sys/timer.h>
#include <stdlib.h>
#include <string.h>
using namespace cell::Gcm;  // API GCM 475: funciones en cell::Gcm (SetFlip/Flush/SetWaitFlip)

namespace ps3gpu {
namespace {
const uint32_t FB_COUNT = 2;
const uint32_t CMD_BYTES = 1 * 1024 * 1024;
void *g_host_cmd = 0;
uint32_t *g_fb[FB_COUNT] = {0, 0};
uint32_t g_offset[FB_COUNT] = {0, 0};
uint32_t g_width = 0, g_height = 0, g_pitch = 0, g_bytes = 0, g_map_bytes = 0;
uint32_t g_front = 0;
bool g_ready = false;
}

bool init(uint32_t width, uint32_t height) {
    if (g_ready) return true;
    if (!width || !height || width > 1920 || height > 1080) return false;
    g_width = width; g_height = height; g_pitch = width * 4; g_bytes = g_pitch * height;
    g_map_bytes = (g_bytes + 0xFFFFFu) & ~0xFFFFFu;
    g_host_cmd = memalign(1024 * 1024, CMD_BYTES);
    if (!g_host_cmd) return false;
    memset(g_host_cmd, 0, CMD_BYTES);
    int rc = cellGcmInit(0x100000, CMD_BYTES, g_host_cmd);
    if (rc != CELL_OK) { free(g_host_cmd); g_host_cmd = 0; return false; }

    // Keep the active output resolution where possible; the framebuffer format is X8R8G8B8.
    CellVideoOutState state;
    memset(&state, 0, sizeof(state));
    rc = cellVideoOutGetState(CELL_VIDEO_OUT_PRIMARY, 0, &state);
    if (rc == CELL_VIDEO_OUT_SUCCEEDED) {
        CellVideoOutConfiguration config;
        memset(&config, 0, sizeof(config));
        // El frontend compone 1280x720: forzar modo 720p para que pitch/resolucion coincidan.
        config.resolutionId = (g_width == 1280 && g_height == 720) ? CELL_VIDEO_OUT_RESOLUTION_720
                                                                    : state.displayMode.resolutionId;
        config.format = CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8;
        config.aspect = CELL_VIDEO_OUT_ASPECT_16_9;
        config.pitch = g_pitch;
        cellVideoOutConfigure(CELL_VIDEO_OUT_PRIMARY, &config, 0, 0);
    }

    for (uint32_t i = 0; i < FB_COUNT; ++i) {
        g_fb[i] = (uint32_t *)memalign(1024 * 1024, g_map_bytes);
        if (!g_fb[i]) { shutdown(); return false; }
        memset(g_fb[i], 0, g_map_bytes);
        rc = cellGcmMapMainMemory(g_fb[i], g_map_bytes, &g_offset[i]);
        if (rc != CELL_OK) { shutdown(); return false; }
        rc = cellGcmSetDisplayBuffer((uint8_t)i, g_offset[i], g_pitch, g_width, g_height);
        if (rc != CELL_OK) { shutdown(); return false; }
    }
    cellGcmSetFlipMode(CELL_GCM_DISPLAY_VSYNC);
    cellGcmSetFlip(0);
    cellGcmFlush();
    cellGcmSetWaitFlip();
    g_front = 0;
    g_ready = true;
    return true;
}

bool present_argb(const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t pitch_bytes) {
    if (!g_ready || !pixels || width != g_width || height != g_height || pitch_bytes < g_pitch) return false;
    uint32_t back = g_front ^ 1u;
    // esperar a que RSX termine de escanear el buffer trasero antes de sobrescribirlo
    while (cellGcmGetFlipStatus() != 0) sys_timer_usleep(300);
    cellGcmResetFlipStatus();
    const uint8_t *src = (const uint8_t *)pixels;
    uint8_t *dst = (uint8_t *)g_fb[back];
    for (uint32_t y = 0; y < height; ++y) memcpy(dst + y * g_pitch, src + y * pitch_bytes, g_pitch);
    // The mapped main-memory framebuffer is visible to RSX after the cache writeback.
    __sync_synchronize();
    cellGcmSetFlip((uint8_t)back);
    cellGcmFlush();
    cellGcmSetWaitFlip();
    g_front = back;
    return true;
}

void shutdown() {
    // GCM owns mappings until process exit; release only PPU allocations here.
    for (uint32_t i = 0; i < FB_COUNT; ++i) { if (g_fb[i]) free(g_fb[i]); g_fb[i] = 0; g_offset[i] = 0; }
    if (g_host_cmd) free(g_host_cmd);
    g_host_cmd = 0; g_ready = false; g_width = g_height = g_pitch = g_bytes = g_map_bytes = 0; g_front = 0;
}
bool ready() { return g_ready; }
}
