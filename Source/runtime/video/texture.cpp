// Unidades de textura: decodificacao dos formatos (todos em ladrilhos 8x8; ETC1 em blocos 4x4), repeticao e
// filtragem. As linhas ficam de baixo para cima. Portado de runtime/src/video/texture.cpp do Clockwork (MIT,
// (c) 2026 watchmakerers). Big-endian: o bloco ETC1 e uma palavra de 64 bits little-endian (le64).
#include "internal.h"
#include "pica.h"
#include "../core/log.h"

namespace pica {
namespace {

enum TexFormat {
    T_RGBA8, T_RGB8, T_RGB5A1, T_RGB565, T_RGBA4, T_IA8, T_RG8, T_I8, T_A8, T_IA4, T_I4, T_A4, T_ETC1, T_ETC1A4
};
const uint32_t BITS[16] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8, 0, 0};

// por unidade: borda, dimensoes, parametros e endereco comecam aqui; os formatos ficam a parte
const uint32_t UNIT_BASE[3] = {TEX0_BORDER, 0x091, 0x099};
const uint32_t UNIT_FORMAT[3] = {TEX0_FORMAT, 0x096, 0x09E};

inline uint8_t clamp255(int v) { return uint8_t(clampv(v, 0, 255)); }
inline int delta3(uint64_t block, int shift) { return int(int64_t(block << (61 - shift)) >> 61); }

Rgba etc1(uint64_t block, uint32_t x, uint32_t y) {
    static const int MODIFIERS[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
    uint32_t texel = 4 * x + y;
    if ((block >> 32) & 1) std::swap(x, y);  // flip: sub-blocos empilhados na vertical
    bool second = x >= 2;
    int r, g, b;
    if ((block >> 33) & 1) {  // diferencial: base de 5 bits, delta de 3 bits com sinal para o segundo
        r = int((block >> 59) & 31), g = int((block >> 51) & 31), b = int((block >> 43) & 31);
        if (second) r += delta3(block, 56), g += delta3(block, 48), b += delta3(block, 40);
        r = expand5(uint32_t(r) & 31), g = expand5(uint32_t(g) & 31), b = expand5(uint32_t(b) & 31);
    } else {
        int shift = second ? 0 : 4;
        r = expand4(uint32_t(block >> (56 + shift)) & 15), g = expand4(uint32_t(block >> (48 + shift)) & 15),
        b = expand4(uint32_t(block >> (40 + shift)) & 15);
    }
    uint32_t table = second ? uint32_t(block >> 34) & 7 : uint32_t(block >> 37) & 7;
    int m = MODIFIERS[table][(block >> texel) & 1];
    if ((block >> (16 + texel)) & 1) m = -m;
    return rgba(clamp255(r + m), clamp255(g + m), clamp255(b + m), 255);
}

Rgba texel(const Texture &t, uint32_t x, uint32_t y) {
    const uint8_t *d = t.data;
    if (t.format >= T_ETC1) {
        bool alpha = t.format == T_ETC1A4;
        const uint8_t *tile = d + ((y / 8) * (t.width / 8) + x / 8) * (alpha ? 64 : 32);
        const uint8_t *sub = tile + ((x % 8) / 4 + 2 * ((y % 8) / 4)) * (alpha ? 16 : 8);
        x %= 4, y %= 4;
        uint8_t a = 255;
        if (alpha) {
            a = expand4(uint32_t(le64(sub) >> (4 * (4 * x + y))) & 15);
            sub += 8;
        }
        Rgba c = etc1(le64(sub), x, y);
        c.a = a;
        return c;
    }
    uint32_t i = tiled_index(x, y, t.width);
    switch (t.format) {
    case T_RGBA8: return fb_decode(FB_RGBA8, d + i * 4);
    case T_RGB8: return fb_decode(FB_RGB8, d + i * 3);
    case T_RGB5A1: return fb_decode(FB_RGB5A1, d + i * 2);
    case T_RGB565: return fb_decode(FB_RGB565, d + i * 2);
    case T_RGBA4: return fb_decode(FB_RGBA4, d + i * 2);
    case T_IA8: return rgba(d[i * 2 + 1], d[i * 2 + 1], d[i * 2 + 1], d[i * 2]);
    case T_RG8: return rgba(d[i * 2 + 1], d[i * 2], 0, 255);
    case T_I8: return rgba(d[i], d[i], d[i], 255);
    case T_A8: return rgba(0, 0, 0, d[i]);
    case T_IA4: {
        uint8_t v = expand4(d[i] >> 4);
        return rgba(v, v, v, expand4(d[i] & 15));
    }
    case T_I4: {
        uint8_t v = expand4((i & 1 ? d[i / 2] >> 4 : d[i / 2]) & 15);
        return rgba(v, v, v, 255);
    }
    case T_A4: return rgba(0, 0, 0, expand4((i & 1 ? d[i / 2] >> 4 : d[i / 2]) & 15));
    default: return rgba(0, 0, 0, 0);
    }
}

// modos 4-7 sao variantes de prender na borda, cor de borda e repetir
inline int wrap(int c, int size, uint32_t mode) {
    switch (mode & 7) {
    case 2:
    case 6:
    case 7: return ((c % size) + size) % size;
    case 3: {
        int p = ((c % (2 * size)) + 2 * size) % (2 * size);
        return p < size ? p : 2 * size - 1 - p;
    }
    default: return clampv(c, 0, size - 1);
    }
}

Rgba fetch(const Texture &t, int x, int y) {
    bool border_s = (t.wrap_s & 3) == 1, border_t = (t.wrap_t & 3) == 1;
    if ((border_s && (x < 0 || x >= int(t.width))) || (border_t && (y < 0 || y >= int(t.height)))) return t.border;
    x = wrap(x, int(t.width), t.wrap_s);
    y = wrap(y, int(t.height), t.wrap_t);
    return texel(t, uint32_t(x), t.height - 1 - uint32_t(y));
}

inline uint8_t mix4(int wx, int wy, uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    int top = a * (16 - wx) + b * wx, bottom = c * (16 - wx) + d * wx;
    return uint8_t((top * (16 - wy) + bottom * wy + 128) >> 8);
}

}  // namespace

Texture load_texture(int unit) {
    Texture t;
    if (!((regs[TEX_CONFIG] >> unit) & 1)) return t;
    const uint32_t *r = &regs[UNIT_BASE[unit]];
    uint32_t param = r[2];
    if (unit == 0 && ((param >> 28) & 7) != 0 && ((param >> 28) & 7) != 3) return t;  // cubo/sombra: ainda nao
    t.height = r[1] & 0x7FF;
    t.width = (r[1] >> 16) & 0x7FF;
    t.format = regs[UNIT_FORMAT[unit]] & 0xF;
    t.mag_linear = ((param >> 1) & 1) != 0;
    t.min_linear = ((param >> 2) & 1) != 0;
    t.wrap_t = (param >> 8) & 7;
    t.wrap_s = (param >> 12) & 7;
    t.border = rgba(r[0], r[0] >> 8, r[0] >> 16, r[0] >> 24);
    uint32_t bytes = t.width * t.height * BITS[t.format] / 8;
    if (!t.width || !t.height || !bytes || ((t.width | t.height) & 7)) return Texture();
    t.addr = (r[4] & 0x0FFFFFFF) << 3, t.bytes = bytes;
    t.data = phys(t.addr, bytes);
    return t;
}

// a textura inteira em ARGB de 32 bits (ordem do host), linhas na ordem da memoria (linha 0 = v 1): caminho de GPU
void decode_texture_argb(const Texture &t, uint32_t *out, uint32_t pitch_pixels) {
    for (uint32_t y = 0; y < t.height; y++)
        for (uint32_t x = 0; x < t.width; x++) {
            Rgba c = texel(t, x, y);
            out[y * pitch_pixels + x] = (uint32_t(c.a) << 24) | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | c.b;
        }
}

// so o ladrilho 8x8 (tx, ty), mesma saida que decode_texture_argb (teste 12: texturas que o jogo muda em parte a
// cada quadro, como o atlas de 1024x1024 da fase 1-1, so tem os ladrilhos mudados decodificados de novo)
void decode_texture_tile_argb(const Texture &t, uint32_t tx, uint32_t ty, uint32_t *out, uint32_t pitch_pixels) {
    for (uint32_t y = ty * 8; y < ty * 8 + 8; y++)
        for (uint32_t x = tx * 8; x < tx * 8 + 8; x++) {
            Rgba c = texel(t, x, y);
            out[y * pitch_pixels + x] = (uint32_t(c.a) << 24) | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | c.b;
        }
}

Rgba sample_texture(const Texture &t, float u, float v) {
    if (!t.data) return rgba(0, 0, 0, 0);
    float s = u * float(t.width), tt = v * float(t.height);
    if (!is_finite(s) || !is_finite(tt)) return rgba(0, 0, 0, 0);
    s = clampv(s, -1e6f, 1e6f), tt = clampv(tt, -1e6f, 1e6f);
    if (!t.mag_linear) return fetch(t, int(floorf(s)), int(floorf(tt)));

    s -= 0.5f, tt -= 0.5f;
    float fs = floorf(s), ft = floorf(tt);
    int x = int(fs), y = int(ft);
    // pesos de filtro de 4 bits, como no hardware
    int wx = int((s - fs) * 16.0f), wy = int((tt - ft) * 16.0f);
    Rgba c00 = fetch(t, x, y), c10 = fetch(t, x + 1, y), c01 = fetch(t, x, y + 1), c11 = fetch(t, x + 1, y + 1);
    return rgba(mix4(wx, wy, c00.r, c10.r, c01.r, c11.r), mix4(wx, wy, c00.g, c10.g, c01.g, c11.g),
                mix4(wx, wy, c00.b, c10.b, c01.b, c11.b), mix4(wx, wy, c00.a, c10.a, c01.a, c11.a));
}

}  // namespace pica
