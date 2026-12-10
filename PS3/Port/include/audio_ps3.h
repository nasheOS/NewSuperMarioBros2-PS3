#pragma once
#include <stdint.h>
#include <vector>
namespace ps3audio {
// Streaming linear resampler: 32728 Hz stereo S16 (DSP 3DS) -> 48000 Hz stereo float (CellAudio).
class Resampler32728To48000 {
    uint64_t phase;  // posicion en frames fuente, en unidades 1/48000
    int16_t previous[2];

public:
    Resampler32728To48000() : phase(48000) { previous[0] = previous[1] = 0; }
    void convert(const int16_t *src, int frames, std::vector<float> &out);
};
bool init();
void submit_s16_stereo_32728(const int16_t *samples, int frames);
void shutdown();
}  // namespace ps3audio
