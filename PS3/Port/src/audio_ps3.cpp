// PS3 audio: puerto CellAudio 2ch (SDK 475) alimentado por el DSP del runtime.
// 32728 Hz S16 -> resampler -> 48 kHz float en bloques de 256 frames (CELL_AUDIO_BLOCK_SAMPLES),
// ring de CELL_AUDIO_BLOCK_8 bloques en la memoria del puerto (portAddr). Nunca escribir el
// bloque que suena (readIndex): si el write adelanta, se descarta el bloque mas viejo.
#include "../include/audio_ps3.h"
#include <cell/audio.h>
#include <cell/sysmodule.h>
#include <sys/synchronization.h>
#include <string.h>
#include <algorithm>

namespace ps3audio {
namespace {
bool g_initialized = false;
bool g_port_open = false;
uint32_t g_port = 0;
sys_mutex_t g_lock;
float *g_ring = 0;                    // portAddr del SDK
volatile uint32_t *g_read_index = 0;  // readIndexAddr del SDK
uint32_t g_nblock = CELL_AUDIO_BLOCK_8;
uint32_t g_write_block = 0;
Resampler32728To48000 g_resampler;
std::vector<float> g_staging;  // float entrelazado, frames*2
}

bool init() {
    if (g_initialized) return true;
    cellSysmoduleLoadModule(CELL_SYSMODULE_AUDIO);
    if (cellAudioInit() != CELL_OK) return false;
    g_initialized = true;
    sys_mutex_attribute_t attr;
    sys_mutex_attribute_initialize(attr);
    sys_mutex_create(&g_lock, &attr);
    CellAudioPortParam p;
    memset(&p, 0, sizeof(p));
    p.nChannel = CELL_AUDIO_PORT_2CH;
    p.nBlock = CELL_AUDIO_BLOCK_8;
    p.attr = 0;
    p.level = 1.0f;
    if (cellAudioPortOpen(&p, &g_port) != CELL_OK) return false;
    CellAudioPortConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (cellAudioGetPortConfig(g_port, &cfg) != CELL_OK) return false;
    g_ring = (float *)(uintptr_t)cfg.portAddr;
    g_read_index = (volatile uint32_t *)(uintptr_t)cfg.readIndexAddr;
    g_nblock = cfg.nBlock ? (uint32_t)cfg.nBlock : CELL_AUDIO_BLOCK_8;
    if (cfg.portSize) memset(g_ring, 0, cfg.portSize);
    if (cellAudioPortStart(g_port) != CELL_OK) return false;
    g_port_open = true;
    g_write_block = ((*g_read_index) + 1) & (g_nblock - 1);
    return true;
}

void submit_s16_stereo_32728(const int16_t *samples, int frames) {
    if (!g_port_open || !samples || frames <= 0) return;
    sys_mutex_lock(g_lock, 0);
    g_resampler.convert(samples, frames, g_staging);
    const uint32_t block_floats = CELL_AUDIO_BLOCK_SAMPLES * 2;
    while (g_staging.size() >= block_floats) {
        uint32_t read = (*g_read_index) & (g_nblock - 1);
        if (g_write_block == read) {
            // el bloque siguiente es justo el que suena: descartar para no pisarlo
            g_staging.erase(g_staging.begin(), g_staging.begin() + block_floats);
            continue;
        }
        memcpy(g_ring + (size_t)g_write_block * block_floats, &g_staging[0], block_floats * sizeof(float));
        __sync_synchronize();
        g_staging.erase(g_staging.begin(), g_staging.begin() + block_floats);
        g_write_block = (g_write_block + 1) & (g_nblock - 1);
    }
    sys_mutex_unlock(g_lock);
}

void shutdown() {
    if (g_port_open) {
        cellAudioPortStop(g_port);
        cellAudioPortClose(g_port);
    }
    if (g_initialized) cellAudioQuit();
    g_port_open = g_initialized = false;
}
}  // namespace ps3audio
