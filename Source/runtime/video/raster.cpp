// Rasterizador de software: recorte, montagem do triangulo com 4 bits de subpixel, unidades de textura, o
// combinador TEV de seis estagios, testes de alfa/stencil/profundidade e blending, gravando pixels ladrilhados
// direto no alvo na memoria do convidado.
//
// Portado de runtime/src/video/raster.cpp do Clockwork (MIT, (c) 2026 watchmakerers), sem tela larga e sem o
// renderizador de GPU, com o formato do alvo corrigido pelo NSMB2 Recompiled (render_target_format). A matematica
// de ponto fixo segue o hardware (3dbrew, Citra). Ainda nao: texturas procedurais, sombra e cubo, mipmap, gas.
//
// Velocidade: o estado e decodificado uma vez por desenho (begin_draw); os triangulos de um desenho sao juntados e
// rasterizados no fim da lista por varias faixas. Cada faixa e dona de tiras intercaladas de 8 linhas do alvo,
// entao cada pixel ainda ve seus triangulos em ordem. Tudo byte a byte: igual no PC e no Xbox 360.
#include "internal.h"
#include "gpu.h"
#include "pica.h"
#include "../core/log.h"

namespace pica {
namespace {

const uint32_t TEV_STAGE[6] = {0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8};

// floor(x / 255) exato para 0 <= x < 65535
inline int div255(int x) { return (x + 1 + (x >> 8)) >> 8; }

struct TevStage {
    uint8_t csrc[3], cop[3], asrc[3], aop[3];
    uint8_t ccomb, acomb, cscale, ascale;
    bool update_color, update_alpha;
    Rgba constant;
};

// estado por desenho, fixado dos registradores por begin_draw
struct State {
    uint8_t *color, *depth;
    uint32_t width, height, color_format, depth_format, color_bpp, depth_bpp;
    Texture tex[3];
    bool sample_tex[3];
    bool tex2_uses_tex1, tex0_projected;
    TevStage tev[6];
    int tev_count;
    Rgba tev_buffer_init;
    bool wbuffer;
    bool lighting;
    bool fog, fog_flip;
    Rgba fog_color;
    // saida
    bool alpha_test;
    uint32_t alpha_func, alpha_ref;
    bool depth_test, depth_write;
    uint32_t depth_func, depth_max;
    bool stencil;
    uint32_t stencil_func, stencil_ops;
    uint8_t stencil_ref, stencil_mask, stencil_write;
    bool blend;
    uint32_t blend_cfg, logic;
    Rgba blend_const;
    uint32_t write_mask;
    // rasterizador
    uint32_t cull, scissor;
    int sx0, sy0, sx1, sy1;
    float half_w, half_h, vx, vy, depth_scale, depth_offset;
    bool skip;
    uint32_t color_addr, depth_addr;  // os buffers do jogo (para o lote)
    std::shared_ptr<const LightingState> light;
    uint32_t fog_lut[128];
};
State cur;  // o desenho sendo montado

inline uint8_t u8_of(float f) { return uint8_t(clampv(f * 255.0f + 0.5f, 0.0f, 255.0f)); }

// ---- combinador TEV ----

struct Rgb {
    int r, g, b;
};
inline Rgb rgb(int r, int g, int b) {
    Rgb c;
    c.r = r, c.g = g, c.b = b;
    return c;
}

inline Rgb color_operand(Rgba c, uint32_t op) {
    switch (op) {
    case 1: return rgb(255 - c.r, 255 - c.g, 255 - c.b);
    case 2: return rgb(c.a, c.a, c.a);
    case 3: return rgb(255 - c.a, 255 - c.a, 255 - c.a);
    case 4: return rgb(c.r, c.r, c.r);
    case 5: return rgb(255 - c.r, 255 - c.r, 255 - c.r);
    case 8: return rgb(c.g, c.g, c.g);
    case 9: return rgb(255 - c.g, 255 - c.g, 255 - c.g);
    case 12: return rgb(c.b, c.b, c.b);
    case 13: return rgb(255 - c.b, 255 - c.b, 255 - c.b);
    default: return rgb(c.r, c.g, c.b);
    }
}

inline int alpha_operand(Rgba c, uint32_t op) {
    switch (op & 7) {
    case 0: return c.a;
    case 1: return 255 - c.a;
    case 2: return c.r;
    case 3: return 255 - c.r;
    case 4: return c.g;
    case 5: return 255 - c.g;
    case 6: return c.b;
    default: return 255 - c.b;
    }
}

inline int combine(uint32_t op, int a, int b, int c) {
    switch (op) {
    case 0: return a;
    case 1: return div255(a * b);
    case 2: return std::min(a + b, 255);
    case 3: return clampv(a + b - 128, 0, 255);
    case 4: return div255(a * c + b * (255 - c));
    case 5: return std::max(a - b, 0);
    case 8: return std::min((a * b + 255 * c) / 255, 255);
    case 9: return div255(std::min(a + b, 255) * c);
    default: return a;
    }
}

inline int dot3(Rgb a, Rgb b) {
    int r = ((a.r * 2 - 255) * (b.r * 2 - 255) + 128) / 256 + ((a.g * 2 - 255) * (b.g * 2 - 255) + 128) / 256 +
            ((a.b * 2 - 255) * (b.b * 2 - 255) + 128) / 256;
    return clampv(r, 0, 255);
}

// fontes: 0 cor primaria, 1-2 iluminacao por fragmento, 3-5 texturas 0-2, 0xD buffer, 0xE constante, 0xF anterior;
// a textura 3 (procedural) le como zero ate existir
Rgba run_tev(const State &st, Rgba primary, Rgba frag_primary, Rgba frag_secondary, const Rgba tex[3]) {
    Rgba src[16];
    memset(src, 0, sizeof(src));
    src[0x0] = primary;
    src[0x1] = frag_primary, src[0x2] = frag_secondary;
    src[0x3] = tex[0], src[0x4] = tex[1], src[0x5] = tex[2];
    Rgba next_buffer = st.tev_buffer_init;
    src[0xD] = st.tev_buffer_init;
    for (int i = 0; i < st.tev_count; i++) {
        const TevStage &s = st.tev[i];
        src[0xE] = s.constant;
        Rgb c[3];
        int a[3];
        for (int k = 0; k < 3; k++) {
            c[k] = color_operand(src[s.csrc[k]], s.cop[k]);
            a[k] = alpha_operand(src[s.asrc[k]], s.aop[k]);
        }
        Rgba out;
        if (s.ccomb == 6 || s.ccomb == 7) {
            int d = std::min(dot3(c[0], c[1]) << s.cscale, 255);
            out = rgba(d, d, d, 0);
        } else {
            out.r = uint8_t(std::min(combine(s.ccomb, c[0].r, c[1].r, c[2].r) << s.cscale, 255));
            out.g = uint8_t(std::min(combine(s.ccomb, c[0].g, c[1].g, c[2].g) << s.cscale, 255));
            out.b = uint8_t(std::min(combine(s.ccomb, c[0].b, c[1].b, c[2].b) << s.cscale, 255));
        }
        out.a = s.ccomb == 7 ? out.r : uint8_t(std::min(combine(s.acomb, a[0], a[1], a[2]) << s.ascale, 255));
        src[0xF] = out;

        // a fonte "buffer" anda um estagio atras da atualizacao, como no hardware
        src[0xD] = next_buffer;
        if (s.update_color) next_buffer.r = out.r, next_buffer.g = out.g, next_buffer.b = out.b;
        if (s.update_alpha) next_buffer.a = out.a;
    }
    return src[0xF];
}

// um estagio que so repassa o anterior
bool passthrough(const TevStage &s) {
    return s.ccomb == 0 && s.acomb == 0 && s.csrc[0] == 0xF && s.asrc[0] == 0xF && s.cop[0] == 0 && s.aop[0] == 0 &&
           s.cscale == 0 && s.ascale == 0;
}

// ---- saida ----

inline bool test(uint32_t func, uint32_t a, uint32_t b) {
    switch (func & 7) {
    case 0: return false;
    case 1: return true;
    case 2: return a == b;
    case 3: return a != b;
    case 4: return a < b;
    case 5: return a <= b;
    case 6: return a > b;
    default: return a >= b;
    }
}

inline uint8_t stencil_op(uint32_t op, uint8_t old, uint8_t ref) {
    switch (op & 7) {
    case 0: return old;
    case 1: return 0;
    case 2: return ref;
    case 3: return old == 255 ? 255 : uint8_t(old + 1);
    case 4: return old == 0 ? 0 : uint8_t(old - 1);
    case 5: return uint8_t(~old);
    case 6: return uint8_t(old + 1);
    default: return uint8_t(old - 1);
    }
}

inline int channel_of(Rgba c, int channel) { return channel == 0 ? c.r : channel == 1 ? c.g : channel == 2 ? c.b : c.a; }

inline int blend_factor(uint32_t f, int channel, Rgba src, Rgba dst, Rgba constant) {
    switch (f & 0xF) {
    case 0: return 0;
    case 1: return 255;
    case 2: return channel_of(src, channel);
    case 3: return 255 - channel_of(src, channel);
    case 4: return channel_of(dst, channel);
    case 5: return 255 - channel_of(dst, channel);
    case 6: return src.a;
    case 7: return 255 - src.a;
    case 8: return dst.a;
    case 9: return 255 - dst.a;
    case 10: return channel_of(constant, channel);
    case 11: return 255 - channel_of(constant, channel);
    case 12: return constant.a;
    case 13: return 255 - constant.a;
    case 14: return channel == 3 ? 255 : std::min<int>(src.a, 255 - dst.a);
    default: return 255;
    }
}

inline uint8_t blend_channel(uint32_t eq, int s, int sf, int d, int df) {
    int r;
    switch (eq & 7) {
    case 1: r = (s * sf - d * df) / 255; break;
    case 2: r = (d * df - s * sf) / 255; break;
    case 3: r = std::min(s, d); break;
    case 4: r = std::max(s, d); break;
    default: r = (s * sf + d * df) / 255;
    }
    return uint8_t(clampv(r, 0, 255));
}

Rgba blend(const State &st, Rgba src, Rgba dst) {
    uint32_t cfg = st.blend_cfg;
    const Rgba &k = st.blend_const;
    uint32_t eq_rgb = cfg & 7, eq_a = (cfg >> 8) & 7;
    uint32_t sf_rgb = (cfg >> 16) & 0xF, df_rgb = (cfg >> 20) & 0xF, sf_a = (cfg >> 24) & 0xF, df_a = cfg >> 28;
    return rgba(
        blend_channel(eq_rgb, src.r, blend_factor(sf_rgb, 0, src, dst, k), dst.r, blend_factor(df_rgb, 0, src, dst, k)),
        blend_channel(eq_rgb, src.g, blend_factor(sf_rgb, 1, src, dst, k), dst.g, blend_factor(df_rgb, 1, src, dst, k)),
        blend_channel(eq_rgb, src.b, blend_factor(sf_rgb, 2, src, dst, k), dst.b, blend_factor(df_rgb, 2, src, dst, k)),
        blend_channel(eq_a, src.a, blend_factor(sf_a, 3, src, dst, k), dst.a, blend_factor(df_a, 3, src, dst, k)));
}

inline uint8_t logic_op(uint32_t op, uint8_t s, uint8_t d) {
    switch (op & 0xF) {
    case 0: return 0;
    case 1: return s & d;
    case 2: return s & ~d;
    case 3: return s;
    case 4: return 255;
    case 5: return uint8_t(~s);
    case 6: return d;
    case 7: return uint8_t(~d);
    case 8: return uint8_t(~(s & d));
    case 9: return s | d;
    case 10: return uint8_t(~(s | d));
    case 11: return s ^ d;
    case 12: return uint8_t(~(s ^ d));
    case 13: return uint8_t(~s & d);
    case 14: return uint8_t(s | ~d);
    default: return uint8_t(~s | d);
    }
}

// ---- montagem e varredura do triangulo ----

const int ATTR_COUNT = 18;
struct ScreenVertex {
    float x, y, z, inv_w;
    // atributos divididos pela perspectiva: cor rgba, uv tex0, uv tex1, uv tex2, w tex0, quaternion xyzw, visao xyz
    float attr[ATTR_COUNT];
};

ScreenVertex project(const Vertex &v) {
    static const int SRC[ATTR_COUNT] = {COLOR, COLOR + 1, COLOR + 2, COLOR + 3, TEX0, TEX0 + 1, TEX1, TEX1 + 1, TEX2,
                                        TEX2 + 1, TEX0_W, QUAT, QUAT + 1, QUAT + 2, QUAT + 3, VIEW, VIEW + 1, VIEW + 2};
    float inv_w = 1.0f / v.a[POS + 3];
    ScreenVertex s;
    s.x = (v.a[POS] * inv_w + 1.0f) * cur.half_w + cur.vx;
    s.y = (v.a[POS + 1] * inv_w + 1.0f) * cur.half_h + cur.vy;
    s.z = cur.depth_offset + v.a[POS + 2] * inv_w * cur.depth_scale;
    s.inv_w = inv_w;
    for (int i = 0; i < ATTR_COUNT; i++) s.attr[i] = v.a[SRC[i]] * inv_w;
    return s;
}

void shade_pixel(const State &st, int x, int y, const ScreenVertex &v0, const ScreenVertex &v1, const ScreenVertex &v2,
                 float b0, float b1, float b2) {
    // profundidade: z/w e linear na tela; o W-buffer multiplica de volta por w
    float inv_w = b0 * v0.inv_w + b1 * v1.inv_w + b2 * v2.inv_w;
    float w = 1.0f / inv_w;
    float depth = b0 * v0.z + b1 * v1.z + b2 * v2.z;
    if (st.wbuffer) depth *= w;
    depth = clampv(depth, 0.0f, 1.0f);

#define ATTR(i) ((b0 * v0.attr[i] + b1 * v1.attr[i] + b2 * v2.attr[i]) * w)
    Rgba primary = rgba(u8_of(ATTR(0)), u8_of(ATTR(1)), u8_of(ATTR(2)), u8_of(ATTR(3)));
    Rgba tex[3];
    memset(tex, 0, sizeof(tex));
    if (st.sample_tex[0]) {
        float u = ATTR(4), v = ATTR(5);
        if (st.tex0_projected) {
            float q = ATTR(10);
            if (q != 0.0f) u /= q, v /= q;
        }
        tex[0] = sample_texture(st.tex[0], u, v);
    }
    if (st.sample_tex[1]) tex[1] = sample_texture(st.tex[1], ATTR(6), ATTR(7));
    if (st.sample_tex[2])
        tex[2] = st.tex2_uses_tex1 ? sample_texture(st.tex[2], ATTR(6), ATTR(7)) : sample_texture(st.tex[2], ATTR(8), ATTR(9));
    Rgba frag_primary = rgba(0, 0, 0, 0), frag_secondary = rgba(0, 0, 0, 0);
    if (st.lighting) {
        float quat[4] = {ATTR(11), ATTR(12), ATTR(13), ATTR(14)}, view[3] = {ATTR(15), ATTR(16), ATTR(17)};
        Rgba all_tex[4] = {tex[0], tex[1], tex[2], rgba(0, 0, 0, 0)};
        fragment_lighting(*st.light, quat, view, all_tex, frag_primary, frag_secondary);
    }
#undef ATTR
    Rgba color = run_tev(st, primary, frag_primary, frag_secondary, tex);

    if (st.fog) {
        float index = (st.fog_flip ? 1.0f - depth : depth) * 128.0f;
        float i = clampv(floorf(index), 0.0f, 127.0f);
        uint32_t e = st.fog_lut[int(i)];
        float diff = float(int32_t(e << 19) >> 19) / 2047.0f;
        float f = clampv(float((e >> 13) & 0x7FF) / 2047.0f + diff * (index - i), 0.0f, 1.0f);
        color.r = uint8_t(f * color.r + (1.0f - f) * st.fog_color.r);
        color.g = uint8_t(f * color.g + (1.0f - f) * st.fog_color.g);
        color.b = uint8_t(f * color.b + (1.0f - f) * st.fog_color.b);
    }

    if (st.alpha_test && !test(st.alpha_func, color.a, st.alpha_ref)) return;

    uint32_t index = tiled_index(uint32_t(x), st.height - 1 - uint32_t(y), st.width);

    // stencil e profundidade
    if (st.depth) {
        uint8_t *dp = st.depth + index * st.depth_bpp;
        uint32_t stored = st.depth_format == 0 ? load16(dp) : uint32_t(dp[0] | (dp[1] << 8) | (dp[2] << 16));
        uint8_t stencil = st.depth_format == 3 ? dp[3] : 0;
        uint32_t z = uint32_t(depth * float(st.depth_max));
        if (st.stencil && !test(st.stencil_func, st.stencil_ref & st.stencil_mask, stencil & st.stencil_mask)) {
            uint8_t n = stencil_op(st.stencil_ops, stencil, st.stencil_ref);
            dp[3] = uint8_t((stencil & ~st.stencil_write) | (n & st.stencil_write));
            return;
        }
        if (st.depth_test && !test(st.depth_func, z, stored)) {
            if (st.stencil) {
                uint8_t n = stencil_op(st.stencil_ops >> 4, stencil, st.stencil_ref);
                dp[3] = uint8_t((stencil & ~st.stencil_write) | (n & st.stencil_write));
            }
            return;
        }
        if (st.depth_write) {
            if (st.depth_format == 0) {
                store16(dp, z);
            } else {
                dp[0] = uint8_t(z), dp[1] = uint8_t(z >> 8), dp[2] = uint8_t(z >> 16);
            }
        }
        if (st.stencil) {
            uint8_t n = stencil_op(st.stencil_ops >> 8, stencil, st.stencil_ref);
            dp[3] = uint8_t((stencil & ~st.stencil_write) | (n & st.stencil_write));
        }
    }

    if (!st.color) return;
    uint8_t *cp = st.color + index * st.color_bpp;
    Rgba dst = fb_decode(st.color_format, cp);
    Rgba out;
    if (st.blend) {
        out = blend(st, color, dst);
    } else {
        uint32_t op = st.logic;
        out = op == 3 ? color
                      : rgba(logic_op(op, color.r, dst.r), logic_op(op, color.g, dst.g), logic_op(op, color.b, dst.b),
                             logic_op(op, color.a, dst.a));
    }
    uint32_t wm = st.write_mask;
    if (wm != 0xF) {
        if (!(wm & 1)) out.r = dst.r;
        if (!(wm & 2)) out.g = dst.g;
        if (!(wm & 4)) out.b = dst.b;
        if (!(wm & 8)) out.a = dst.a;
    }
    fb_encode(st.color_format, out, cp);
}

// um triangulo pronto para varrer: anti-horario, em ponto fixo de 4 bits
struct Triangle {
    ScreenVertex v[3];
    int64_t x[3], y[3];
    int64_t area;
    int minx, maxx, miny, maxy;
};

std::vector<Triangle> triangles;  // do desenho sendo montado

// desenhos esperando para rasterizar juntos (uma lista de comandos): cada um com seu estado
struct Draw {
    State st;
    std::vector<Triangle> tris;
};
std::vector<Draw *> batch;
std::vector<Draw *> spare;  // reaproveitados (os vetores mantem a capacidade)
int64_t batch_pixels = 0;

inline int64_t fixed4(float v) { return int64_t(round_half_away(clampv(v, -32768.0f, 32768.0f) * 16.0f)); }

bool setup(const ScreenVertex &a, const ScreenVertex &b, const ScreenVertex &c, Triangle &t) {
    t.v[0] = a, t.v[1] = b, t.v[2] = c;
    t.x[0] = fixed4(a.x), t.y[0] = fixed4(a.y), t.x[1] = fixed4(b.x), t.y[1] = fixed4(b.y);
    t.x[2] = fixed4(c.x), t.y[2] = fixed4(c.y);
    int64_t area = (t.x[1] - t.x[0]) * (t.y[2] - t.y[0]) - (t.y[1] - t.y[0]) * (t.x[2] - t.x[0]);
    // modo 1 mantem os triangulos horarios, modo 2 os anti-horarios (y para cima)
    if ((cur.cull == 1 && area >= 0) || (cur.cull == 2 && area <= 0) || area == 0) return false;
    if (area < 0) {  // deixa o sentido anti-horario
        std::swap(t.v[1], t.v[2]);
        std::swap(t.x[1], t.x[2]), std::swap(t.y[1], t.y[2]);
        area = -area;
    }
    t.area = area;
    t.minx = std::max(int(min3(t.x[0], t.x[1], t.x[2]) >> 4), 0);
    t.miny = std::max(int(min3(t.y[0], t.y[1], t.y[2]) >> 4), 0);
    t.maxx = std::min(int((max3(t.x[0], t.x[1], t.x[2]) + 15) >> 4), int(cur.width) - 1);
    t.maxy = std::min(int((max3(t.y[0], t.y[1], t.y[2]) + 15) >> 4), int(cur.height) - 1);
    if (cur.scissor == 3) {
        t.minx = std::max(t.minx, cur.sx0), t.miny = std::max(t.miny, cur.sy0);
        t.maxx = std::min(t.maxx, cur.sx1), t.maxy = std::min(t.maxy, cur.sy1);
    }
    return t.minx <= t.maxx && t.miny <= t.maxy;
}

// varre as linhas [y0, y1] de um triangulo
void rasterize(const State &st, const Triangle &t, int y0, int y1) {
    y0 = std::max(y0, t.miny), y1 = std::min(y1, t.maxy);
    if (y0 > y1) return;
    // a aresta i e a oposta ao vertice i; regra de desempate "topo-esquerda" para arestas comuns serem desenhadas
    // uma vez so
    int64_t ea[3], eb[3], ec[3], bias[3];
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3, k = (i + 2) % 3;
        int64_t dx = t.x[k] - t.x[j], dy = t.y[k] - t.y[j];
        ea[i] = -dy, eb[i] = dx, ec[i] = dy * t.x[j] - dx * t.y[j];
        bias[i] = (dy > 0 || (dy == 0 && dx < 0)) ? 0 : -1;
    }
    float inv_area = 1.0f / float(t.area);
    for (int y = y0; y <= y1; y++) {
        int64_t py = int64_t(y) * 16 + 8, px = int64_t(t.minx) * 16 + 8;
        int64_t w0 = ea[0] * px + eb[0] * py + ec[0], w1 = ea[1] * px + eb[1] * py + ec[1],
                w2 = ea[2] * px + eb[2] * py + ec[2];
        for (int x = t.minx; x <= t.maxx; x++, w0 += ea[0] * 16, w1 += ea[1] * 16, w2 += ea[2] * 16) {
            if (w0 + bias[0] < 0 || w1 + bias[1] < 0 || w2 + bias[2] < 0) continue;
            if (st.scissor == 1 && x >= st.sx0 && x <= st.sx1 && y >= st.sy0 && y <= st.sy1) continue;
            shade_pixel(st, x, y, t.v[0], t.v[1], t.v[2], float(w0) * inv_area, float(w1) * inv_area,
                        float(w2) * inv_area);
        }
    }
}

// ---- faixas ----

const int STRIP = 8;  // linhas por tira, um ladrilho de altura

// rasteriza as tiras da faixa `lane`, desenho a desenho, em ordem
void raster_lane(int lane, int lanes, void *) {
    for (size_t d = 0; d < batch.size(); d++) {
        const Draw &draw = *batch[d];
        for (size_t i = 0; i < draw.tris.size(); i++) {
            const Triangle &t = draw.tris[i];
            for (int s = (t.miny / STRIP / lanes) * lanes + lane; s * STRIP <= t.maxy; s += lanes)
                rasterize(draw.st, t, s * STRIP, s * STRIP + STRIP - 1);
        }
    }
}

// ---- recorte (homogeneo, antes da divisao) ----

Vertex lerp(const Vertex &a, const Vertex &b, float t) {
    Vertex r;
    for (int i = 0; i < SEMANTIC_COUNT; i++) r.a[i] = a.a[i] + (b.a[i] - a.a[i]) * t;
    return r;
}

inline float plane_distance(const Vertex &v, int plane) {
    const float *p = &v.a[POS];
    switch (plane) {
    case 0: return p[3] - p[0];
    case 1: return p[3] + p[0];
    case 2: return p[3] - p[1];
    case 3: return p[3] + p[1];
    case 4: return -p[2];          // z <= 0
    case 5: return p[3] + p[2];    // z >= -w
    default: return p[3] - 1e-5f;  // w > 0
    }
}

void latch_output_merger() {
    uint32_t a = regs[ALPHA_TEST];
    cur.alpha_test = (a & 1) != 0, cur.alpha_func = (a >> 4) & 7, cur.alpha_ref = (a >> 8) & 0xFF;
    uint32_t dm = regs[DEPTH_COLOR_MASK];
    bool can_write = regs[DEPTH_STENCIL_WRITE_ALLOW] != 0;
    cur.depth_test = (dm & 1) != 0, cur.depth_func = (dm >> 4) & 7;
    cur.depth_write = ((dm >> 12) & 1) && can_write;
    cur.write_mask = (dm >> 8) & 0xF;
    cur.depth_max = cur.depth_format == 0 ? 0xFFFF : 0xFFFFFF;
    uint32_t s = regs[STENCIL_TEST];
    cur.stencil = cur.depth_format == 3 && (s & 1);
    cur.stencil_func = (s >> 4) & 7, cur.stencil_ref = uint8_t(s >> 16), cur.stencil_mask = uint8_t(s >> 24);
    cur.stencil_write = can_write ? uint8_t(s >> 8) : 0;
    cur.stencil_ops = regs[STENCIL_OP];
    cur.blend = ((regs[COLOR_OP] >> 8) & 1) != 0;
    cur.blend_cfg = regs[BLEND_FUNC];
    uint32_t b = regs[BLEND_COLOR];
    cur.blend_const = rgba(b, b >> 8, b >> 16, b >> 24);
    cur.logic = regs[LOGIC_OP] & 0xF;
}

inline int32_t sext10(uint32_t v) { return int32_t(v << 22) >> 22; }

void latch_rasterizer() {
    cur.cull = regs[CULL_MODE] & 3;
    cur.scissor = regs[SCISSOR_MODE] & 3;
    cur.sx0 = int(regs[SCISSOR_MIN] & 0x3FF), cur.sy0 = int((regs[SCISSOR_MIN] >> 16) & 0x3FF);
    cur.sx1 = int(regs[SCISSOR_MAX] & 0x3FF), cur.sy1 = int((regs[SCISSOR_MAX] >> 16) & 0x3FF);
    cur.half_w = f24(regs[VIEWPORT_WIDTH]), cur.half_h = f24(regs[VIEWPORT_HEIGHT]);
    cur.vx = float(sext10(regs[VIEWPORT_XY] & 0x3FF)), cur.vy = float(sext10((regs[VIEWPORT_XY] >> 16) & 0x3FF));
    cur.depth_scale = f24(regs[DEPTH_SCALE]), cur.depth_offset = f24(regs[DEPTH_OFFSET]);
    cur.wbuffer = !(regs[DEPTHMAP_ENABLE] & 1);
}

void latch_tev() {
    uint32_t buffer_config = regs[TEV_BUFFER_CONFIG];
    for (int i = 0; i < 6; i++) {
        const uint32_t *r = &regs[TEV_STAGE[i]];
        TevStage &s = cur.tev[i];
        for (int k = 0; k < 3; k++) {
            s.csrc[k] = uint8_t((r[0] >> (4 * k)) & 0xF), s.asrc[k] = uint8_t((r[0] >> (16 + 4 * k)) & 0xF);
            s.cop[k] = uint8_t((r[1] >> (4 * k)) & 0xF), s.aop[k] = uint8_t((r[1] >> (12 + 4 * k)) & 7);
        }
        s.ccomb = uint8_t(r[2] & 0xF), s.acomb = uint8_t((r[2] >> 16) & 0xF);
        s.constant = rgba(r[3], r[3] >> 8, r[3] >> 16, r[3] >> 24);
        s.cscale = uint8_t(r[4] & 3), s.ascale = uint8_t((r[4] >> 16) & 3);
        if (s.cscale == 3) s.cscale = 2;
        if (s.ascale == 3) s.ascale = 2;
        s.update_color = i < 4 && ((buffer_config >> (8 + i)) & 1);
        s.update_alpha = i < 4 && ((buffer_config >> (12 + i)) & 1);
    }
    cur.tev_count = 6;
    while (cur.tev_count > 0 && passthrough(cur.tev[cur.tev_count - 1])) cur.tev_count--;
    uint32_t b = regs[TEV_BUFFER_COLOR];
    cur.tev_buffer_init = rgba(b, b >> 8, b >> 16, b >> 24);

    // so amostra as texturas que algum estagio le (ou que a iluminacao usa para sombra/relevo)
    bool used[16];
    memset(used, 0, sizeof(used));
    for (int i = 0; i < cur.tev_count; i++)
        for (int k = 0; k < 3; k++) used[cur.tev[i].csrc[k]] = used[cur.tev[i].asrc[k]] = true;
    uint32_t c0 = regs[LIGHTING_CONFIG0];
    bool lighting_reads_tex = cur.lighting && ((c0 & 1) || ((c0 >> 28) & 3));
    for (int u = 0; u < 3; u++) cur.sample_tex[u] = (used[3 + u] || lighting_reads_tex) && cur.tex[u].data;
}

}  // namespace

void begin_draw() {
    if (gpu::active()) {  // caminho de GPU: o estado vai para o lote da GPU
        gpu::begin_draw();
        return;
    }
    cur.skip = true;
    uint32_t dim = regs[FB_DIM];
    cur.width = dim & 0x7FF;
    cur.height = ((dim >> 12) & 0x3FF) + 1;
    if (!cur.width || cur.height < 2) return;
    cur.color_format = render_target_format(regs[COLOR_FORMAT]);
    cur.depth_format = regs[DEPTH_FORMAT] & 3;
    cur.color_bpp = fb_bpp(cur.color_format);
    cur.depth_bpp = cur.depth_format == 0 ? 2 : cur.depth_format == 3 ? 4 : 3;
    uint32_t pixels = cur.width * cur.height;
    uint32_t color_addr = (regs[COLOR_ADDR] & 0x0FFFFFFF) << 3, depth_addr = (regs[DEPTH_ADDR] & 0x0FFFFFFF) << 3;
    cur.color = regs[COLOR_WRITE_ALLOW] ? phys(color_addr, pixels * cur.color_bpp) : nullptr;
    bool depth_used = regs[DEPTH_STENCIL_READ_ALLOW] || regs[DEPTH_STENCIL_WRITE_ALLOW];
    cur.depth = depth_used && regs[DEPTH_ADDR] ? phys(depth_addr, pixels * cur.depth_bpp) : nullptr;
    if (!cur.color && !cur.depth) return;
    static const uint32_t TEX_ADDR_REGS[3] = {TEX0_ADDR, 0x095, 0x09D};
    for (int u = 0; u < 3; u++) {
        // render-to-texture: os desenhos ainda na fila precisam cair antes deste amostrar
        uint32_t tex = (regs[TEX_ADDR_REGS[u]] & 0x0FFFFFFF) << 3;
        bool hit = false;
        for (size_t d = 0; d < batch.size() && !hit; d++)
            hit = tex && (tex == batch[d]->st.color_addr || tex == batch[d]->st.depth_addr);
        if (hit) {
            flush_draws();
            break;
        }
    }
    cur.color_addr = color_addr, cur.depth_addr = depth_addr;

    for (int i = 0; i < 3; i++) cur.tex[i] = load_texture(i);
    cur.tex2_uses_tex1 = ((regs[TEX_CONFIG] >> 13) & 1) != 0;
    cur.tex0_projected = ((regs[TEX0_PARAM] >> 28) & 7) == 3;
    cur.lighting = !(regs[LIGHTING_OFF] & 1);
    if (cur.lighting) cur.light = latch_lighting();
    else cur.light.reset();
    uint32_t fog = regs[TEV_BUFFER_CONFIG];
    cur.fog = (fog & 7) == 5, cur.fog_flip = ((fog >> 16) & 1) != 0;
    if (cur.fog) memcpy(cur.fog_lut, fog_lut, sizeof(cur.fog_lut));
    uint32_t fc = regs[FOG_COLOR];
    cur.fog_color = rgba(fc, fc >> 8, fc >> 16, 255);
    latch_tev();
    latch_output_merger();
    latch_rasterizer();
    triangles.clear();
    cur.skip = false;
}

void end_draw() {
    if (gpu::active()) {
        gpu::end_draw();
        return;
    }
    if (cur.skip || triangles.empty()) return;
    for (size_t i = 0; i < triangles.size(); i++) {
        const Triangle &t = triangles[i];
        batch_pixels += int64_t(t.maxx - t.minx + 1) * (t.maxy - t.miny + 1);
    }
    Draw *d;
    if (!spare.empty()) {
        d = spare.back();
        spare.pop_back();
    } else {
        d = new Draw;
    }
    d->st = cur;
    d->tris.swap(triangles);
    triangles.clear();
    batch.push_back(d);
}

void flush_draws() {
    if (gpu::active()) {
        gpu::flush();
        return;
    }
    if (batch.empty()) return;
    if (batch_pixels < 8192) {  // lotes pequenos nao compensam acordar as faixas
        for (size_t d = 0; d < batch.size(); d++)
            for (size_t i = 0; i < batch[d]->tris.size(); i++) {
                const Triangle &t = batch[d]->tris[i];
                rasterize(batch[d]->st, t, t.miny, t.maxy);
            }
    } else {
        run_lanes(raster_lane, nullptr);
    }
    for (size_t d = 0; d < batch.size(); d++) {
        batch[d]->tris.clear();
        batch[d]->st.light.reset();
        spare.push_back(batch[d]);
    }
    batch.clear();
    batch_pixels = 0;
}

void draw_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2) {
    bool to_gpu = gpu::active();
    if (!to_gpu && cur.skip) return;
    Vertex buf_a[16], buf_b[16];
    Vertex *in = buf_a, *out = buf_b;
    in[0] = v0, in[1] = v1, in[2] = v2;
    int n = 3;
    // recorte so quando algum vertice esta fora
    bool inside = true;
    for (int i = 0; i < 3 && inside; i++)
        for (int plane = 0; plane < 7 && inside; plane++) inside = plane_distance(in[i], plane) >= 0;
    for (int plane = 0; plane < 7 && n >= 3 && !inside; plane++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const Vertex &a = in[i], &b = in[(i + 1) % n];
            float da = plane_distance(a, plane), db = plane_distance(b, plane);
            if (da >= 0) {
                if (m < 15) out[m++] = a;
            }
            if ((da >= 0) != (db >= 0) && m < 15) out[m++] = lerp(a, b, da / (da - db));
        }
        std::swap(in, out);
        n = m;
    }
    if (n < 3) return;
    if (to_gpu) {  // a GPU projeta, faz o culling e rasteriza
        for (int i = 1; i + 1 < n; i++) gpu::triangle(in[0], in[i], in[i + 1]);
        return;
    }
    ScreenVertex s[16];
    for (int i = 0; i < n; i++) s[i] = project(in[i]);
    for (int i = 1; i + 1 < n; i++) {
        triangles.push_back(Triangle());
        if (!setup(s[0], s[i], s[i + 1], triangles.back())) triangles.pop_back();
    }
}

}  // namespace pica
