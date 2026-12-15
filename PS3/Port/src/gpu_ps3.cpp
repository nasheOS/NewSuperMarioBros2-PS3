// PS3 RSX scanout backend (SN Systems / SDK 4.75).
// This presents a CPU-produced ARGB framebuffer. It is NOT yet the PICA200 draw/shader backend.
#include "../include/gpu_ps3.h"
#include <cell/gcm.h>
#include <sysutil/sysutil_sysparam.h>  // SDK 475: CellVideoOut* vive aqui (no existe cell/video_out.h)
#include <sys/timer.h>
#include <stdlib.h>
#include <string.h>
#include "../../../Source/runtime/core/log.h"
using namespace cell::Gcm;  // API GCM 475: funciones en cell::Gcm (SetFlip/Flush/SetWaitFlip)

namespace ps3gpu {
namespace {
const uint32_t FB_COUNT = 2;
const uint32_t CMD_BYTES = 4 * 1024 * 1024;  // host heap (cmd buffer 0x10000 dentro, como el sample)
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
    // Resolver la salida real ANTES de configurar: forzar 720p puede dejar flips sin
    // completar en TVs/salidas que no negocian ese modo (pantalla negra colgada).
    uint32_t native_id = 0;
    {
        CellVideoOutState st;
        memset(&st, 0, sizeof(st));
        if (cellVideoOutGetState(CELL_VIDEO_OUT_PRIMARY, 0, &st) == CELL_VIDEO_OUT_SUCCEEDED) {
            CellVideoOutResolution res;
            memset(&res, 0, sizeof(res));
            if (cellVideoOutGetResolution(st.displayMode.resolutionId, &res) == CELL_VIDEO_OUT_SUCCEEDED && res.width && res.height) {
                width = res.width;
                height = res.height;
                native_id = st.displayMode.resolutionId;
            }
        }
    }
    g_width = width; g_height = height; g_pitch = width * 4; g_bytes = g_pitch * height;
    g_map_bytes = (g_bytes + 0xFFFFFu) & ~0xFFFFFu;
    LOG("gpu_ps3: init %ux%u (nativo id=%u)", width, height, (unsigned)native_id);
    g_host_cmd = memalign(1024 * 1024, CMD_BYTES);
    if (!g_host_cmd) { LOG("gpu_ps3: memalign fallo"); return false; }
    memset(g_host_cmd, 0, CMD_BYTES);
    // Como el sample oficial basic: cmd buffer 0x10000 dentro de un heap de 4 MiB.
    // (Antes: cmd de 1 MiB sobre heap de 1 MiB, sin heap libre para RSX.)
    int rc = cellGcmInit(0x10000, CMD_BYTES, g_host_cmd);
    LOG("gpu_ps3: cellGcmInit rc=%08x", (unsigned)rc);
    if (rc != CELL_OK) { free(g_host_cmd); g_host_cmd = 0; return false; }

    // Keep the active output resolution where possible; the framebuffer format is X8R8G8B8.
    CellVideoOutState state;
    memset(&state, 0, sizeof(state));
    LOG("gpu_ps3: cellVideoOutGetState...");
    rc = cellVideoOutGetState(CELL_VIDEO_OUT_PRIMARY, 0, &state);
    LOG("gpu_ps3: GetState rc=%08x resId=%u", (unsigned)rc, (unsigned)state.displayMode.resolutionId);
    if (rc == CELL_VIDEO_OUT_SUCCEEDED) {
        CellVideoOutConfiguration cur;
        memset(&cur, 0, sizeof(cur));
        int grc = cellVideoOutGetConfiguration(CELL_VIDEO_OUT_PRIMARY, &cur, 0);
        LOG("gpu_ps3: getConfig rc=%08x resId=%u fmt=%u aspect=%u pitch=%u", (unsigned)grc,
            (unsigned)cur.resolutionId, (unsigned)cur.format, (unsigned)cur.aspect, (unsigned)cur.pitch);
        CellVideoOutConfiguration config;
        memset(&config, 0, sizeof(config));
        config.resolutionId = state.displayMode.resolutionId;  // modo nativo actual, sin forzar
        config.format = CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8;
        config.aspect = state.displayMode.aspect;  // aspect real (16_9 forzado colgaba en 480p)
        config.pitch = g_pitch;
        bool same = grc == CELL_VIDEO_OUT_SUCCEEDED && cur.resolutionId == config.resolutionId &&
                    cur.format == config.format && cur.aspect == config.aspect && cur.pitch == config.pitch;
        if (same) {
            LOG("gpu_ps3: config ya vigente, se omite Configure");
        } else {
            LOG("gpu_ps3: cellVideoOutConfigure resId=%u aspect=%u pitch=%u...", (unsigned)config.resolutionId,
                (unsigned)config.aspect, (unsigned)g_pitch);
            int crc = cellVideoOutConfigure(CELL_VIDEO_OUT_PRIMARY, &config, 0, 0);
            LOG("gpu_ps3: cellVideoOutConfigure rc=%08x", (unsigned)crc);
        }
    }

    for (uint32_t i = 0; i < FB_COUNT; ++i) {
        LOG("gpu_ps3: buffer %u memalign %u bytes...", (unsigned)i, (unsigned)g_map_bytes);
        g_fb[i] = (uint32_t *)memalign(1024 * 1024, g_map_bytes);
        if (!g_fb[i]) { LOG("gpu_ps3: buffer %u memalign FALLO", (unsigned)i); shutdown(); return false; }
        memset(g_fb[i], 0, g_map_bytes);
        LOG("gpu_ps3: buffer %u cellGcmMapMainMemory...", (unsigned)i);
        rc = cellGcmMapMainMemory(g_fb[i], g_map_bytes, &g_offset[i]);
        LOG("gpu_ps3: buffer %u MapMainMemory rc=%08x offset=%08x", (unsigned)i, (unsigned)rc, (unsigned)g_offset[i]);
        if (rc != CELL_OK) { shutdown(); return false; }
        LOG("gpu_ps3: buffer %u cellGcmSetDisplayBuffer...", (unsigned)i);
        rc = cellGcmSetDisplayBuffer((uint8_t)i, g_offset[i], g_pitch, g_width, g_height);
        LOG("gpu_ps3: buffer %u SetDisplayBuffer rc=%08x", (unsigned)i, (unsigned)rc);
        if (rc != CELL_OK) { shutdown(); return false; }
    }
    LOG("gpu_ps3: buffers registrados, primer flip");
    cellGcmSetFlipMode(CELL_GCM_DISPLAY_VSYNC);
    LOG("gpu_ps3: cellGcmSetFlip(0)...");
    cellGcmSetFlip(0);
    LOG("gpu_ps3: cellGcmFlush...");
    cellGcmFlush();
    LOG("gpu_ps3: flush ok, esperando flip (timeout)...");
    // Poll con timeout en vez de SetWaitFlip (que puede esperar para siempre).
    for (int spin = 0; spin < 200 && cellGcmGetFlipStatus() != 0; spin++) sys_timer_usleep(1000);
    cellGcmResetFlipStatus();
    g_front = 0;
    g_ready = true;
    LOG("gpu_ps3: listo");
    return true;
}

bool present_argb(const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t pitch_bytes) {
    if (!g_ready || !pixels || !width || !height || pitch_bytes < width * 4) return false;
    uint32_t back = g_front ^ 1u;
    // Esperar a que RSX termine de escanear el buffer trasero (con timeout: si el
    // modo de video no completa flips, no quedar colgado para siempre).
    for (int spin = 0; spin < 200 && cellGcmGetFlipStatus() != 0; spin++) sys_timer_usleep(300);
    cellGcmResetFlipStatus();
    const uint32_t *src = pixels;
    uint32_t *dst = g_fb[back];
    if (width == g_width && height == g_height && pitch_bytes == g_pitch) {
        memcpy(dst, src, g_bytes);
    } else {
        // Escalar nearest-neighbour del tamano compuesto a la salida nativa.
        for (uint32_t y = 0; y < g_height; ++y) {
            const uint32_t *srow = src + (y * height / g_height) * (pitch_bytes / 4);
            uint32_t *drow = dst + y * g_width;
            for (uint32_t x = 0; x < g_width; ++x) drow[x] = srow[x * width / g_width];
        }
    }
    // The mapped main-memory framebuffer is visible to RSX after the cache writeback.
    __sync_synchronize();
    cellGcmSetFlip((uint8_t)back);
    cellGcmFlush();
    cellGcmSetWaitFlip();
    g_front = back;
    static uint32_t s_frames = 0;
    if (++s_frames == 1 || (s_frames % 600) == 0) LOG("gpu_ps3: frame %u presentado", (unsigned)s_frames);
    return true;
}

void shutdown() {
    // GCM owns mappings until process exit; release only PPU allocations here.
    for (uint32_t i = 0; i < FB_COUNT; ++i) { if (g_fb[i]) free(g_fb[i]); g_fb[i] = 0; g_offset[i] = 0; }
    if (g_host_cmd) free(g_host_cmd);
    g_host_cmd = 0; g_ready = false; g_width = g_height = g_pitch = g_bytes = g_map_bytes = 0; g_front = 0;
}
bool ready() { return g_ready; }
uint32_t width() { return g_width; }
uint32_t height() { return g_height; }
}
