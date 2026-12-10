// Streaming linear resampler: 32728 Hz stereo S16 (3DS DSP) -> 48000 Hz stereo float.
// La clase vive en audio_ps3.h; aqui va la conversion. Continuidad entre paquetes de
// 160 frames del DSP guardando el ultimo frame como previo del siguiente.
#include "../include/audio_ps3.h"

namespace ps3audio {
void Resampler32728To48000::convert(const int16_t *src, int frames, std::vector<float> &out) {
    if (!src || frames <= 0) return;
    std::vector<int16_t> in(2 * (frames + 1));
    in[0] = previous[0];
    in[1] = previous[1];
    for (int i = 0; i < frames * 2; ++i) in[i + 2] = src[i];
    previous[0] = src[(frames - 1) * 2];
    previous[1] = src[(frames - 1) * 2 + 1];
    uint64_t end = (uint64_t)(frames + 1) * 48000ull;
    while (phase < end) {
        uint32_t i = (uint32_t)(phase / 48000ull);
        uint32_t frac = (uint32_t)(phase % 48000ull);
        for (int ch = 0; ch < 2; ++ch) {
            int32_t a = in[i * 2 + ch], b = in[(i + 1) * 2 + ch];
            float v = (float)(a + ((int64_t)(b - a) * frac) / 48000) / 32768.0f;
            out.push_back(v);
        }
        phase += 32728ull;
    }
    phase -= end;
}
}  // namespace ps3audio
