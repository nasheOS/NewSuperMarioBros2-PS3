// Motor de transferencia de imagem (copias ladrilhado <-> linear com conversao de formato e reducao),
// TextureCopy e leitura dos framebuffers das telas. Portado de runtime/src/video/transfer.cpp do Clockwork (MIT,
// (c) 2026 watchmakerers), com o caminho rapido RGB565 do NSMB2 Recompiled (MIT, Okxmir). Tudo byte a byte.
#include "gpu.h"
#include "internal.h"
#include "pica.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../core/os.h"

namespace pica {

void add_transfer_time(int64_t ns);

namespace {

// ponteiro do host para `size` bytes num endereco virtual do convidado ou fisico da GPU
uint8_t *any_ptr(uint32_t addr, uint32_t size) {
    uint8_t *p = phys(addr, size);
    if (p) return p;
    if (!size || uint64_t(addr) + size > mem::SPACE) return nullptr;
    for (uint32_t page = mem::page_down(addr); page < addr + size; page += mem::PAGE)
        if (!mem::is_committed(page)) return nullptr;
    return mem::ptr(addr);
}

}  // namespace

void convert_transfer(const uint8_t *src, uint32_t in_w, uint32_t in_h, uint8_t *dst, uint32_t out_w, uint32_t out_h,
                      uint32_t flags) {
    bool flip = (flags & 1) != 0, input_linear = (flags & 2) != 0, tiled_both = (flags & 0x20) != 0;
    uint32_t in_fmt = (flags >> 8) & 7, out_fmt = (flags >> 12) & 7;
    uint32_t scale = (flags >> 24) & 3;
    uint32_t hs = scale ? 1 : 0, vs_ = scale == 2 ? 1 : 0;
    uint32_t w = out_w >> hs, h = out_h >> vs_;
    uint32_t ibpp = fb_bpp(in_fmt), obpp = fb_bpp(out_fmt);

    // NSMB2 Recompiled: estas transferencias RGB565 so desladrilham/recortam. Copia os pixels empacotados direto,
    // preservando todos os bits e visitando a memoria na ordem dos ladrilhos.
    if (in_fmt == FB_RGB565 && out_fmt == FB_RGB565 && !input_linear && !tiled_both && !scale && w <= in_w &&
        h <= in_h && (in_w % 8) == 0 && (w % 8) == 0 && (h % 8) == 0 &&
        (src + size_t(in_w) * in_h * 2 <= dst || dst + size_t(w) * h * 2 <= src)) {
        for (uint32_t y = 0; y < h; y += 8)
            for (uint32_t x = 0; x < w; x += 8) {
                const uint8_t *tile = src + 2 * (y * in_w + x * 8);
                for (uint32_t row = 0; row < 8; row++) {
                    uint32_t target_y = flip ? h - 1 - (y + row) : y + row;
                    uint8_t *target = dst + 2 * (target_y * w + x);
                    for (uint32_t col = 0; col < 8; col += 2) memcpy(target + col * 2, tile + morton8(col, row) * 2, 4);
                }
            }
        return;
    }

    for (uint32_t y = 0; y < h; y++) {
        uint32_t oy = flip ? h - 1 - y : y;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t ix = x << hs, iy = y << vs_;
            uint32_t sx = std::min(ix, in_w - 1), sy = std::min(iy, in_h - 1);
            uint32_t so = (input_linear && !tiled_both ? sx + sy * in_w : tiled_index(sx, sy, in_w)) * ibpp;
            Rgba c = fb_decode(in_fmt, src + so);
            if (scale) {
                uint32_t r = c.r, g = c.g, b = c.b, a = c.a, n = 1;
                for (uint32_t dy = 0; dy <= vs_; dy++)
                    for (uint32_t dx = 0; dx <= hs; dx++) {
                        if (!dx && !dy) continue;
                        uint32_t px = std::min(ix + dx, in_w - 1), py = std::min(iy + dy, in_h - 1);
                        uint32_t po = (input_linear && !tiled_both ? px + py * in_w : tiled_index(px, py, in_w)) * ibpp;
                        Rgba d = fb_decode(in_fmt, src + po);
                        r += d.r, g += d.g, b += d.b, a += d.a, n++;
                    }
                c = rgba(r / n, g / n, b / n, a / n);
            }
            uint32_t o = (input_linear || tiled_both) ? tiled_index(x, oy, w) : x + oy * w;
            fb_encode(out_fmt, c, dst + o * obpp);
        }
    }
}

void display_transfer(uint32_t in, uint32_t out, uint32_t in_dims, uint32_t out_dims, uint32_t flags) {
    LOG_GPU("display transfer %08x %ux%u -> %08x %ux%u flags %08x", in, in_dims & 0xFFFF, in_dims >> 16, out,
            out_dims & 0xFFFF, out_dims >> 16, flags);
    uint32_t in_w = in_dims & 0xFFFF, in_h = in_dims >> 16;
    uint32_t out_w = out_dims & 0xFFFF, out_h = out_dims >> 16;
    uint32_t in_fmt = (flags >> 8) & 7, out_fmt = (flags >> 12) & 7, scale = (flags >> 24) & 3;
    if (flags & 8) {
        LOG("pica: transferencia em modo de copia crua nao suportada");
        return;
    }
    if (in_fmt > 4 || out_fmt > 4 || !in_w || !in_h || !out_w || !out_h) return;
    uint32_t w = out_w >> (scale ? 1 : 0), h = out_h >> (scale == 2 ? 1 : 0);
    if (gpu::active()) {
        if (gpu::display_transfer(in, out, in_w, in_h, out_w, out_h, flags)) return;  // feita na GPU
        gpu::before_cpu_read(in, in_w * in_h * fb_bpp(in_fmt));  // a imagem pode estar so na GPU
    }
    const uint8_t *src = any_ptr(in, in_w * in_h * fb_bpp(in_fmt));
    uint8_t *dst = any_ptr(out, w * h * fb_bpp(out_fmt));
    if (!src || !dst) {
        LOG("pica: transferencia %08x -> %08x fora da memoria mapeada", in, out);
        return;
    }
    uint64_t t0 = os::now_ns();
    vram_written(out, w * h * fb_bpp(out_fmt));  // Teste 14: antes e depois da escrita (ver RequestDma no gsp)
    convert_transfer(src, in_w, in_h, dst, out_w, out_h, flags);
    vram_written(out, w * h * fb_bpp(out_fmt));
    add_transfer_time(int64_t(os::now_ns() - t0));
}

void texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line, uint32_t) {
    LOG_GPU("texture copy %08x -> %08x (%#x bytes)", in, out, size);
    size &= ~15u;
    uint32_t in_width = (in_line & 0xFFFF) * 16, in_gap = (in_line >> 16) * 16;
    uint32_t out_width = (out_line & 0xFFFF) * 16, out_gap = (out_line >> 16) * 16;
    if (!size || !in_width || !out_width) return;
    // extensao total com os vaos, para conferir o mapeamento
    uint64_t in_span = uint64_t(size) / in_width * (in_width + in_gap) + in_width;
    uint64_t out_span = uint64_t(size) / out_width * (out_width + out_gap) + out_width;
    if (gpu::active()) gpu::before_cpu_read(in, uint32_t(std::min<uint64_t>(in_span, 0x10000000)));
    const uint8_t *src = any_ptr(in, uint32_t(std::min<uint64_t>(in_span, 0x10000000)));
    uint8_t *dst = any_ptr(out, uint32_t(std::min<uint64_t>(out_span, 0x10000000)));
    if (!src || !dst) {
        LOG("pica: texture copy %08x -> %08x fora da memoria mapeada", in, out);
        return;
    }
    uint32_t ipos = 0, opos = 0;
    vram_written(out, uint32_t(std::min<uint64_t>(out_span, 0x10000000)));  // Teste 14: antes e depois
    while (size) {
        uint32_t n = min3(in_width - ipos, out_width - opos, size);
        memmove(dst, src, n);
        src += n, dst += n, ipos += n, opos += n, size -= n;
        if (ipos == in_width) src += in_gap, ipos = 0;
        if (opos == out_width) dst += out_gap, opos = 0;
    }
    vram_written(out, uint32_t(std::min<uint64_t>(out_span, 0x10000000)));
}

void read_lcd(uint32_t addr, uint32_t stride, uint32_t format, int width, uint32_t *out) {
    const int height = 240;
    format &= 7;
    if (format > 4) format = FB_RGB8;
    uint32_t bpp = fb_bpp(format);
    if (stride < uint32_t(height) * bpp) stride = uint32_t(height) * bpp;
    const uint8_t *fb = any_ptr(addr, stride * uint32_t(width));
    if (!fb) {
        memset(out, 0, size_t(width) * height * 4);
        return;
    }
    // as telas varrem giradas: cada linha da memoria e uma coluna da tela, comecando pelo pixel de baixo
    for (int x = 0; x < width; x++) {
        const uint8_t *col = fb + size_t(x) * stride;
        for (int y = 0; y < height; y++) {
            Rgba c = fb_decode(format, col + size_t(height - 1 - y) * bpp);
            out[size_t(y) * width + x] = 0xFF000000u | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | c.b;
        }
    }
}

}  // namespace pica
