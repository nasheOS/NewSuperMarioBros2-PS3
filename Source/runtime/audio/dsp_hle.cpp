// HLE do firmware do DSP. O jogo e o DSP dividem duas copias ("regioes") de um bloco da RAM do DSP; o jogo
// preenche a de contador de quadro mais novo, o DSP le essa e grava os resultados na outra. Layout e comportamento
// do 3dbrew e do audio_core do Citra, que documentaram as estruturas do firmware.
//
// Portado de runtime/src/audio/dsp_hle.cpp do Clockwork (MIT, (c) 2026 watchmakerers). Dentro de uma regiao os
// inteiros de varias palavras sao "middle-endian" (duas metades de 16 bits, a alta primeiro), salvo indicacao;
// floats, amostras PCM16 e as palavras de "sujo" sao little-endian: no Xbox 360 lidos com le32/le16.
#include "dsp_hle.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../frontend/frontend.h"
#include "../video/pica.h"

namespace audio {

uint64_t decoded_samples = 0;

namespace {

const uint32_t REGION0 = 0x1FF50000, REGION1 = 0x1FF70000;
const int SOURCES = 24;

// deslocamentos dentro de uma regiao (endereco de palavra do DSP - 0x8000, vezes dois)
const uint32_t FRAME_COUNTER = 0x7FFE;
const uint32_t SOURCE_CONFIG = 0x3D24, SOURCE_CONFIG_SIZE = 192;
const uint32_t SOURCE_STATUS = 0x0D00, SOURCE_STATUS_SIZE = 12;
const uint32_t ADPCM_COEFFS = 0x4F24;  // 16 x s16 por voz
const uint32_t DSP_CONFIG = 0x2860;
const uint32_t DSP_STATUS = 0x0800;
const uint32_t FINAL_SAMPLES = 0x0A80;
const uint32_t INTERMEDIATE = 0x2924;  // duas mixagens auxiliares de 4 canais x 160 s32

// campos da configuracao de uma voz
const uint32_t C_DIRTY = 0, C_GAIN = 4, C_RATE = 52, C_INTERP = 56, C_FILTERS = 58, C_SIMPLE = 60, C_BIQUAD = 64,
               C_BUFFERS_DIRTY = 74, C_BUFFERS = 76, C_ENABLE = 160, C_SYNC = 162, C_PLAY_POS = 164, C_ADDR = 172,
               C_LENGTH = 176, C_FLAGS1 = 180, C_ADPCM_PS = 182, C_ADPCM_YN = 184, C_FLAGS2 = 188,
               C_BUFFER_ID = 190;
// bits de "sujo"
const uint32_t D_FORMAT = 1u << 0, D_MONO_STEREO = 1u << 1, D_ADPCM_COEFFS = 1u << 2, D_PARTIAL_EMBEDDED = 1u << 3,
               D_PARTIAL_RESET = 1u << 4, D_ENABLE = 1u << 16, D_INTERP = 1u << 17, D_RATE = 1u << 18,
               D_QUEUE = 1u << 19, D_PLAY_POS = 1u << 21, D_FILTERS = 1u << 22, D_SIMPLE = 1u << 23,
               D_BIQUAD = 1u << 24, D_GAIN0 = 1u << 25, D_SYNC = 1u << 28, D_RESET = 1u << 29,
               D_EMBEDDED = 1u << 30;
const uint8_t PCM8 = 0, PCM16 = 1, ADPCM = 2;

struct Sample {
    int16_t c[2];
    int16_t &operator[](int i) { return c[i]; }
    int16_t operator[](int i) const { return c[i]; }
};
inline Sample sample(int l, int r) {
    Sample s;
    s.c[0] = int16_t(l), s.c[1] = int16_t(r);
    return s;
}
struct Quad {
    int32_t c[4];
    int32_t &operator[](int i) { return c[i]; }
    int32_t operator[](int i) const { return c[i]; }
};
typedef Sample FrameBuf[SAMPLES_PER_FRAME];
typedef Quad QuadBuf[SAMPLES_PER_FRAME];

inline int16_t clamp16(int32_t v) { return int16_t(clampv(v, -32768, 32767)); }

// ---- acesso a regiao ----

struct Region {
    uint8_t *base;
    explicit Region(uint8_t *b) : base(b) {}
    uint8_t *at(uint32_t off) const { return base + off; }
    uint16_t u16(uint32_t off) const { return uint16_t(base[off] | (base[off + 1] << 8)); }
    int16_t s16(uint32_t off) const { return int16_t(u16(off)); }
    uint32_t u32le(uint32_t off) const { return u16(off) | (uint32_t(u16(off + 2)) << 16); }
    uint32_t u32dsp(uint32_t off) const { return (uint32_t(u16(off)) << 16) | u16(off + 2); }
    float f32(uint32_t off) const { return bits_float(u32le(off)); }
    void put16(uint32_t off, uint32_t v) const {
        base[off] = uint8_t(v);
        base[off + 1] = uint8_t(v >> 8);
    }
    void put32le(uint32_t off, uint32_t v) const {
        put16(off, v);
        put16(off + 2, v >> 16);
    }
    void put32dsp(uint32_t off, uint32_t v) const {
        put16(off, v >> 16);
        put16(off + 2, v);
    }
};

// ---- filtros por voz ----

struct Filters {
    bool simple_on, biquad_on;
    int32_t s_b0, s_a1;
    Sample s_y1;
    int32_t b_a1, b_a2, b_b0, b_b1, b_b2;
    Sample b_x1, b_x2, b_y1, b_y2;

    Filters() { enable(false, false); }

    void enable(bool simple, bool biquad) {
        simple_on = simple, biquad_on = biquad;
        if (!simple) s_b0 = 1 << 15, s_a1 = 0, s_y1 = sample(0, 0);
        if (!biquad) {
            b_a1 = b_a2 = b_b1 = b_b2 = 0, b_b0 = 1 << 14;
            b_x1 = b_x2 = b_y1 = b_y2 = sample(0, 0);
        }
    }

    void process(FrameBuf &frame) {
        for (int i = 0; i < SAMPLES_PER_FRAME; i++) {
            Sample &x = frame[i];
            if (simple_on) {
                for (int c = 0; c < 2; c++) x[c] = clamp16((s_b0 * x[c] + s_a1 * s_y1[c]) >> 15);
                s_y1 = x;
            }
            if (biquad_on) {
                Sample y;
                for (int c = 0; c < 2; c++)
                    y[c] = clamp16((b_b0 * x[c] + b_b1 * b_x1[c] + b_b2 * b_x2[c] + b_a1 * b_y1[c] + b_a2 * b_y2[c]) >> 14);
                b_x2 = b_x1, b_x1 = x, b_y2 = b_y1, b_y1 = y;
                x = y;
            }
        }
    }
};

// ---- vozes ----

struct Buffer {
    uint32_t addr, length;
    uint8_t adpcm_ps;
    int16_t yn1, yn2;
    bool adpcm_dirty, looping;
    uint16_t id;
    bool stereo;
    uint8_t format;
    bool from_queue;
    uint32_t play_position;
    bool has_played;
};

void decode(uint8_t format, bool stereo, uint32_t addr, uint32_t count, const int16_t coeffs[16], int16_t &yn1,
            int16_t &yn2, std::vector<Sample> &out) {
    out.clear();
    uint32_t channels = stereo ? 2 : 1;
    uint32_t bytes = format == PCM8 ? count * channels : format == PCM16 ? count * channels * 2 : (count + 13) / 14 * 8;
    const uint8_t *p = pica::phys(addr & ~3u, bytes);
    if (!p) return;
    out.resize(count);
    decoded_samples += count;
    if (format == PCM8) {
        for (uint32_t i = 0; i < count; i++) {
            int l = int8_t(p[i * channels]) * 256;
            out[i] = sample(l, stereo ? int8_t(p[i * 2 + 1]) * 256 : l);
        }
    } else if (format == PCM16) {
        for (uint32_t i = 0; i < count; i++) {
            int16_t l = int16_t(le16(p + i * channels * 2));
            int16_t r = stereo ? int16_t(le16(p + i * 4 + 2)) : l;
            out[i] = sample(l, r);
        }
    } else {  // DSP-ADPCM: quadros de 8 bytes com um byte de escala/preditor e 14 amostras de 4 bits
        // por quadro de 8 bytes (sem divisao por amostra: no Xenon um divw custa dezenas de ciclos)
        int y1 = yn1, y2 = yn2;
        for (uint32_t i = 0; i < count;) {
            const uint8_t *frame = p + (i / 14) * 8;
            int scale = 1 << (frame[0] & 0xF), idx = (frame[0] >> 4) & 7;
            int c1 = coeffs[idx * 2], c2 = coeffs[idx * 2 + 1];
            for (uint32_t k = i % 14; k < 14 && i < count; k++, i++) {
                int nibble = (k & 1) ? frame[1 + k / 2] & 0xF : frame[1 + k / 2] >> 4;
                if (nibble >= 8) nibble -= 16;
                int v = (((nibble * scale) << 11) + 0x400 + c1 * y1 + c2 * y2) >> 11;
                v = clampv(v, -32768, 32767);
                y2 = y1, y1 = v;
                out[i] = sample(v, v);
            }
        }
        yn1 = int16_t(y1), yn2 = int16_t(y2);
    }
}

bool buffer_id_less(uint16_t id, const Buffer &x) { return id < x.id; }

struct Voice {
    bool enabled;
    uint16_t sync_count;
    float rate;
    uint8_t interp;
    float gain[3][4], ramp_start[3][4];
    bool ramp_active[3];
    Filters filters;
    int16_t coeffs[16];
    int16_t yn1, yn2;
    uint8_t format;
    bool stereo;

    std::vector<Buffer> queue;  // em ordem de id, o menor primeiro

    // o buffer tocando; `pos` indexa `samples`
    std::vector<Sample> samples;
    size_t pos;
    uint32_t sample_number;
    uint32_t cur_addr, cur_length;
    uint8_t cur_format;
    bool cur_stereo, cur_looping;
    uint16_t cur_id, last_id;
    bool buffer_update;

    // interpolacao
    uint64_t fpos;
    Sample xn1, xn2;

    FrameBuf frame;

    Voice() { clear(); }

    void clear() {
        enabled = false;
        sync_count = 0;
        rate = 1.0f;
        interp = 0;
        memset(gain, 0, sizeof(gain));
        memset(ramp_start, 0, sizeof(ramp_start));
        memset(ramp_active, 0, sizeof(ramp_active));
        filters = Filters();
        memset(coeffs, 0, sizeof(coeffs));
        yn1 = yn2 = 0;
        format = PCM16;
        stereo = false;
        queue.clear();
        samples.clear();
        pos = 0;
        sample_number = 0;
        cur_addr = cur_length = 0;
        cur_format = PCM16;
        cur_stereo = cur_looping = false;
        cur_id = last_id = 0;
        buffer_update = false;
        fpos = 0;
        xn1 = xn2 = sample(0, 0);
        memset(frame, 0, sizeof(frame));
    }

    bool empty() const { return pos >= samples.size(); }

    void enqueue(const Buffer &b) {
        std::vector<Buffer>::iterator it = std::upper_bound(queue.begin(), queue.end(), b.id, buffer_id_less);
        queue.insert(it, b);
    }

    static Buffer make_buffer(uint32_t addr, uint32_t length, uint8_t ps, int16_t yn1, int16_t yn2, bool adpcm_dirty,
                              bool looping, uint16_t id, bool stereo, uint8_t format, bool from_queue,
                              uint32_t play_position) {
        Buffer b;
        b.addr = addr, b.length = length, b.adpcm_ps = ps, b.yn1 = yn1, b.yn2 = yn2, b.adpcm_dirty = adpcm_dirty;
        b.looping = looping, b.id = id, b.stereo = stereo, b.format = format, b.from_queue = from_queue;
        b.play_position = play_position, b.has_played = false;
        return b;
    }

    void parse(const Region &r, uint32_t c, uint32_t coeff_off) {
        uint32_t dirty = r.u32le(c + C_DIRTY);
        if (!dirty) return;
        LOG_DSP("voz %u sujo %08x liga %u formato %u flags1 %04x taxa %g ganho0 %g %g end %08x tam %u fila %04x",
                (c - SOURCE_CONFIG) / SOURCE_CONFIG_SIZE, dirty, r.at(c + C_ENABLE)[0], (r.u16(c + C_FLAGS1) >> 2) & 3,
                r.u16(c + C_FLAGS1), double(r.f32(c + C_RATE)), double(r.f32(c + C_GAIN)),
                double(r.f32(c + C_GAIN + 4)), r.u32dsp(c + C_ADDR), r.u32dsp(c + C_LENGTH), r.u16(c + C_BUFFERS_DIRTY));
        if (dirty & D_RESET) clear();
        if (dirty & D_PARTIAL_RESET) queue.clear();
        if (dirty & D_ENABLE) enabled = r.at(c + C_ENABLE)[0] != 0;
        if (dirty & D_SYNC) sync_count = r.u16(c + C_SYNC);
        if (dirty & D_RATE) {
            rate = r.f32(c + C_RATE);
            if (!(rate > 0.0f)) rate = 1.0f;
        }
        if (dirty & D_ADPCM_COEFFS)
            for (int i = 0; i < 16; i++) coeffs[i] = r.s16(coeff_off + 2 * i);
        for (int m = 0; m < 3; m++) {
            if (!(dirty & (D_GAIN0 << m))) continue;
            memcpy(ramp_start[m], gain[m], sizeof(gain[m]));
            ramp_active[m] = true;
            for (int ch = 0; ch < 4; ch++) gain[m][ch] = r.f32(c + C_GAIN + 16 * m + 4 * ch);
        }
        if (dirty & D_FILTERS) {
            uint16_t f = r.u16(c + C_FILTERS);
            filters.enable((f & 1) != 0, (f & 2) != 0);
        }
        if (dirty & D_SIMPLE) filters.s_b0 = r.s16(c + C_SIMPLE), filters.s_a1 = r.s16(c + C_SIMPLE + 2);
        if (dirty & D_BIQUAD) {
            filters.b_a2 = r.s16(c + C_BIQUAD), filters.b_a1 = r.s16(c + C_BIQUAD + 2);
            filters.b_b2 = r.s16(c + C_BIQUAD + 4), filters.b_b1 = r.s16(c + C_BIQUAD + 6);
            filters.b_b0 = r.s16(c + C_BIQUAD + 8);
        }
        if (dirty & D_INTERP) interp = r.at(c + C_INTERP)[0];
        uint16_t flags1 = r.u16(c + C_FLAGS1), flags2 = r.u16(c + C_FLAGS2);
        if (dirty & (D_FORMAT | D_EMBEDDED)) format = uint8_t((flags1 >> 2) & 3);
        if (dirty & (D_MONO_STEREO | D_EMBEDDED)) stereo = (flags1 & 3) == 2;
        uint32_t play_position = dirty & D_PLAY_POS ? r.u32dsp(c + C_PLAY_POS) : 0;

        // dados novos gravados no buffer PCM16 que esta tocando
        if ((dirty & D_PARTIAL_EMBEDDED) && format == PCM16) {
            int16_t a = 0, b = 0;
            decode(PCM16, stereo, cur_addr, r.u32dsp(c + C_LENGTH), coeffs, a, b, samples);
            cur_length = r.u32dsp(c + C_LENGTH), cur_stereo = stereo, cur_format = format;
            cur_looping = (flags2 & 2) != 0;
            pos = std::min<size_t>(sample_number, samples.size());
            if (samples.size() < sample_number) sample_number = 0, pos = 0;
        }
        if (dirty & D_EMBEDDED) {
            int32_t length = int32_t(r.u32dsp(c + C_LENGTH));
            if (length >= 0) {
                uint16_t ps = r.u16(c + C_ADPCM_PS);
                enqueue(make_buffer(r.u32dsp(c + C_ADDR), uint32_t(length), uint8_t(ps), r.s16(c + C_ADPCM_YN),
                                    r.s16(c + C_ADPCM_YN + 2), (flags2 & 1) != 0, (flags2 & 2) != 0,
                                    r.u16(c + C_BUFFER_ID), stereo, format, false, play_position));
            }
        }
        if (dirty & D_QUEUE) {
            uint16_t which = r.u16(c + C_BUFFERS_DIRTY);
            for (int i = 0; i < 4; i++) {
                if (!(which & (1 << i))) continue;
                uint32_t b = c + C_BUFFERS + 20 * i;
                int32_t length = int32_t(r.u32dsp(b + 4));
                if (length < 0) continue;
                enqueue(make_buffer(r.u32dsp(b), uint32_t(length), uint8_t(r.u16(b + 8)), r.s16(b + 10), r.s16(b + 12),
                                    r.at(b + 14)[0] != 0, r.at(b + 15)[0] != 0, r.u16(b + 16), stereo, format, true, 0));
            }
            r.put16(c + C_BUFFERS_DIRTY, 0);
        }
        r.put32le(c + C_DIRTY, 0);
    }

    bool dequeue() {
        if (queue.empty()) return false;
        Buffer b = queue.front();
        queue.erase(queue.begin());
        if (b.adpcm_dirty) yn1 = b.yn1, yn2 = b.yn2;
        decode(b.format, b.stereo, b.addr, b.length, coeffs, yn1, yn2, samples);
        pos = 0;
        if (samples.empty() && b.length) {
            static bool warned = false;
            if (!warned) LOG("dsp: buffer de voz em %08x fora da memoria visivel a GPU", b.addr);
            warned = true;
            return true;
        }
        sample_number = b.has_played ? 0 : b.play_position;
        cur_addr = b.addr, cur_length = b.length, cur_stereo = b.stereo, cur_format = b.format;
        cur_looping = b.looping, cur_id = b.id, last_id = 0;
        buffer_update = b.from_queue && !b.has_played;
        if (b.looping) {
            b.has_played = true;
            enqueue(b);
        }
        pos = std::min<size_t>(sample_number, samples.size());
        return true;
    }

    const Sample &at(size_t k) const { return k == 0 ? xn2 : k == 1 ? xn1 : samples[pos + k - 2]; }

    // reamostragem linear (ou vizinho mais proximo) do buffer atual para frame[out...]
    void resample(size_t &out) {
        if (empty()) return;
        size_t avail = samples.size() - pos + 2;  // com xn2, xn1 na frente
        const uint64_t ONE = 1ull << 24;
        uint64_t step = uint64_t(double(rate) * double(ONE));
        size_t i = 0;
        while (out < size_t(SAMPLES_PER_FRAME)) {
            i = size_t(fpos >> 24);
            if (i + 2 >= avail) {
                i = avail - 2;
                break;
            }
            const Sample &x0 = at(i), &x1 = at(i + 1);
            uint64_t frac = fpos & (ONE - 1);
            if (interp == 2) {
                frame[out++] = x0;
            } else {
                Sample s;
                for (int ch = 0; ch < 2; ch++) {
                    int64_t d = clampv<int64_t>(int64_t(x1[ch]) - x0[ch], -32768, 32767);
                    s[ch] = int16_t(x0[ch] + int64_t(frac) * d / int64_t(ONE));
                }
                frame[out++] = s;
            }
            fpos += step;
        }
        Sample n2 = at(i), n1 = at(i + 1);
        xn2 = n2, xn1 = n1;
        fpos -= uint64_t(i) << 24;
        pos += i;
        sample_number += uint32_t(i);
    }

    void generate() {
        memset(frame, 0, sizeof(frame));
        // um buffer PCM16 em laco pode ser reabastecido enquanto toca (musica em streaming)
        // Teste 09: so a janela que este quadro consome (taxa * 160 amostras + folga), nao o resto inteiro do buffer.
        // Antes cada quadro (~204/s) decodificava de novo todo o resto da musica: no Xenon isso ocupava a thread dos
        // timers com a trava do kernel presa e o jogo quase parava depois do "novo jogo" (teste 08 no console).
        bool window_cut = false;
        if (cur_looping && cur_format == PCM16 && cur_addr && sample_number < cur_length && !samples.empty()) {
            uint32_t channels = cur_stereo ? 2 : 1;
            int16_t a = 0, b = 0;
            static std::vector<Sample> fresh;
            uint32_t left = cur_length - sample_number;
            uint32_t need = uint32_t(std::max(rate, 0.0f) * float(SAMPLES_PER_FRAME)) + 64;
            window_cut = need < left;
#if !defined(_XBOX)
            static const bool old_way = getenv("NSMB2_AUDIO_FULL_DECODE") != nullptr;  // PC: medir o jeito antigo
            if (old_way) window_cut = false;
#endif
            decode(PCM16, cur_stereo, (cur_addr & ~3u) + sample_number * channels * 2, window_cut ? need : left,
                   coeffs, a, b, fresh);
            if (!fresh.empty()) samples.swap(fresh), pos = 0;
        }
        if (empty()) {
            if (dequeue()) return;
            enabled = false;
            buffer_update = true;
            last_id = cur_id;
            cur_id = 0;
            return;
        }
        size_t out = 0;
        while (out < size_t(SAMPLES_PER_FRAME)) {
            if (window_cut && empty()) {  // nao deve acontecer: a janela cobre o quadro inteiro
                static bool told = false;
                if (!told) LOG("dsp: janela do streaming curta demais (taxa %g)", double(rate));
                told = true;
            }
            if (empty() && !dequeue()) break;
            resample(out);
            if (empty() && out < size_t(SAMPLES_PER_FRAME) && queue.empty()) break;
        }
        filters.process(frame);
    }

    void mix_into(QuadBuf &dest, int m) {
        if (!enabled) {
            memcpy(ramp_start[m], gain[m], sizeof(gain[m]));
            ramp_active[m] = false;
            return;
        }
        const float *g = gain[m], *s = ramp_start[m];
        // Teste 09: saida sem ganho (o comum: a maioria das vozes so vai para a mixagem principal) nao soma nada; no
        // Xenon cada conversao float->int custa caro, e eram 4 por amostra em 3 mixagens das 24 vozes
        bool silent = true;
        for (int ch = 0; ch < 4; ch++)
            if (g[ch] != 0.0f || (ramp_active[m] && s[ch] != 0.0f)) silent = false;
        if (silent) {
            ramp_active[m] = false;
            return;
        }
        if (!ramp_active[m]) {
            const float k0 = g[0], k1 = g[1], k2 = g[2], k3 = g[3];
            for (int i = 0; i < SAMPLES_PER_FRAME; i++) {
                const float l = float(frame[i][0]), r = float(frame[i][1]);
                dest[i][0] += int32_t(k0 * l);
                dest[i][1] += int32_t(k1 * r);
                dest[i][2] += int32_t(k2 * l);
                dest[i][3] += int32_t(k3 * r);
            }
            return;
        }
        for (int i = 0; i < SAMPLES_PER_FRAME; i++) {
            float t = float(i) / float(SAMPLES_PER_FRAME - 1);
            float k[4];
            for (int ch = 0; ch < 4; ch++) k[ch] = ramp_active[m] ? s[ch] + (g[ch] - s[ch]) * t : g[ch];
            dest[i][0] += int32_t(k[0] * frame[i][0]);
            dest[i][1] += int32_t(k[1] * frame[i][1]);
            dest[i][2] += int32_t(k[2] * frame[i][0]);
            dest[i][3] += int32_t(k[3] * frame[i][1]);
        }
        if (ramp_active[m]) memcpy(ramp_start[m], gain[m], sizeof(gain[m])), ramp_active[m] = false;
    }

    void status(const Region &w, uint32_t off) {
        w.at(off)[0] = enabled;
        w.at(off)[1] = buffer_update;
        buffer_update = false;
        w.put16(off + 2, sync_count);
        w.put32dsp(off + 4, sample_number);
        w.put16(off + 8, cur_id);
        w.put16(off + 10, last_id);
    }
};

struct Mixer {
    float volume[3];  // mestre, retorno aux 0, retorno aux 1
    bool aux_enabled[2];
    uint16_t output_format;
    QuadBuf buffers[3];

    Mixer() { clear(); }
    void clear() {
        volume[0] = volume[1] = volume[2] = 0;
        aux_enabled[0] = aux_enabled[1] = false;
        output_format = 1;
        memset(buffers, 0, sizeof(buffers));
    }

    void parse(const Region &r) {
        uint32_t dirty = r.u32le(DSP_CONFIG);
        if (!dirty) return;
        LOG_DSP("mixer sujo %08x mestre %g formato %u aux %u %u", dirty, double(r.f32(DSP_CONFIG + 4)),
                r.u16(DSP_CONFIG + 22), r.u16(DSP_CONFIG + 40), r.u16(DSP_CONFIG + 42));
        if (dirty & (1u << 8)) aux_enabled[0] = r.u16(DSP_CONFIG + 40) != 0;
        if (dirty & (1u << 9)) aux_enabled[1] = r.u16(DSP_CONFIG + 42) != 0;
        if (dirty & (1u << 16)) volume[0] = r.f32(DSP_CONFIG + 4);
        if (dirty & (1u << 24)) volume[1] = r.f32(DSP_CONFIG + 8);
        if (dirty & (1u << 25)) volume[2] = r.f32(DSP_CONFIG + 12);
        if (dirty & (1u << 26)) output_format = r.u16(DSP_CONFIG + 22);
        r.put32le(DSP_CONFIG, 0);
    }
};

Voice *voices = nullptr;  // 24, alocadas na primeira vez (cada uma tem quadro e vetores)
Mixer *mixer = nullptr;
QuadBuf mixes[3];

void ensure() {
    if (!voices) voices = new Voice[SOURCES];
    if (!mixer) mixer = new Mixer;
}

// a regiao que o jogo gravou por ultimo (contador de quadro maior, com volta)
bool region1_is_current() {
    uint16_t f0 = Region(mem::ptr(REGION0)).u16(FRAME_COUNTER), f1 = Region(mem::ptr(REGION1)).u16(FRAME_COUNTER);
    if (f0 == 0xFFFF && f1 != 0xFFFE) return true;
    if (f1 == 0xFFFF && f0 != 0xFFFE) return false;
    return f0 <= f1;
}

}  // namespace

void reset() {
    ensure();
    for (int i = 0; i < SOURCES; i++) voices[i].clear();
    mixer->clear();
}

// Teste 11 (NSMB2-16): o quadro em tres fases. As fases que leem e gravam a RAM do DSP (tick_in, tick_out) rodam com
// a trava do kernel, como no 3DS/Citra o jogo so ve a RAM do DSP entre dois quadros; so a mixagem (tick_mix) roda
// sem ela. No teste 09/10 o quadro inteiro rodava sem a trava, em paralelo com a thread de som do jogo: o estado das
// vozes era gravado enquanto o jogo o lia e a configuracao era lida enquanto o jogo a escrevia. O jogo achava que uma
// voz tinha acabado, reaproveitava os buffers dela ainda na fila e a fila virava um circulo (congelamento).
namespace {
bool g_one = false;      // a regiao de leitura deste quadro e a 1
int16_t g_out[SAMPLES_PER_FRAME * 2];
}  // namespace

void tick_in() {
    ensure();
    g_one = region1_is_current();
    Region read(mem::ptr(g_one ? REGION1 : REGION0));
    for (int i = 0; i < SOURCES; i++) voices[i].parse(read, SOURCE_CONFIG + i * SOURCE_CONFIG_SIZE, ADPCM_COEFFS + i * 32);

    // barramentos aux: com um aux ligado o jogo processa essa mixagem na CPU, lendo-a da regiao de escrita e
    // devolvendo-a pela regiao de leitura um quadro depois
    mixer->parse(read);
    for (int a = 0; a < 2; a++) {
        if (!mixer->aux_enabled[a]) continue;
        uint32_t base = INTERMEDIATE + a * 4 * SAMPLES_PER_FRAME * 4;
        for (int s = 0; s < SAMPLES_PER_FRAME; s++)
            for (int ch = 0; ch < 4; ch++)
                mixer->buffers[a + 1][s][ch] = int32_t(read.u32le(base + (ch * SAMPLES_PER_FRAME + s) * 4));
    }
}

void tick_mix() {
    ensure();
    memset(mixes, 0, sizeof(mixes));
    for (int i = 0; i < SOURCES; i++) {
        Voice &v = voices[i];
        if (v.enabled) v.generate();
        for (int m = 0; m < 3; m++) v.mix_into(mixes[m], m);
    }
    for (int a = 0; a < 2; a++)
        if (!mixer->aux_enabled[a]) memcpy(mixer->buffers[a + 1], mixes[a + 1], sizeof(QuadBuf));
    memcpy(mixer->buffers[0], mixes[0], sizeof(QuadBuf));

    int16_t *out = g_out;
    memset(g_out, 0, sizeof(g_out));
    for (int m = 0; m < 3; m++) {
        float g = mixer->volume[m];
        for (int s = 0; s < SAMPLES_PER_FRAME; s++) {
            const Quad &q = mixer->buffers[m][s];
            int16_t l, r;
            if (mixer->output_format == 0) {
                l = r = clamp16(int32_t((g * q[0] + g * q[1] + g * q[2] + g * q[3]) / 2));
            } else {
                l = clamp16(int32_t(g * q[0] + g * q[2]));
                r = clamp16(int32_t(g * q[1] + g * q[3]));
            }
            out[s * 2] = clamp16(out[s * 2] + l);
            out[s * 2 + 1] = clamp16(out[s * 2 + 1] + r);
        }
    }
    frontend::play_audio(g_out, SAMPLES_PER_FRAME);
}

void tick_out() {
    ensure();
    Region write(mem::ptr(g_one ? REGION0 : REGION1));
    for (int i = 0; i < SOURCES; i++) voices[i].status(write, SOURCE_STATUS + i * SOURCE_STATUS_SIZE);
    for (int a = 0; a < 2; a++) {
        if (!mixer->aux_enabled[a]) continue;
        uint32_t base = INTERMEDIATE + a * 4 * SAMPLES_PER_FRAME * 4;
        for (int s = 0; s < SAMPLES_PER_FRAME; s++)
            for (int ch = 0; ch < 4; ch++)
                write.put32le(base + (ch * SAMPLES_PER_FRAME + s) * 4, uint32_t(mixes[a + 1][s][ch]));
    }
    for (int s = 0; s < SAMPLES_PER_FRAME * 2; s++) write.put16(FINAL_SAMPLES + s * 2, uint16_t(g_out[s]));
    write.put16(DSP_STATUS, 0);
    write.put16(DSP_STATUS + 2, 0);
}

void tick() {
    tick_in();
    tick_mix();
    tick_out();
}

}  // namespace audio
