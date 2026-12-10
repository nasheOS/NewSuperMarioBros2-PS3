#pragma once
// PICA200, a GPU do 3DS: listas de comandos, processamento de vertices e um rasterizador de software que desenha
// direto na VRAM/FCRAM do convidado, entao alvos, texturas e transferencias veem a mesma memoria que o jogo.
// Portado de runtime/src/video/pica.h do Clockwork (MIT, (c) 2026 watchmakerers).
#include "../core/base.h"

namespace pica {

// endereco fisico da GPU -> endereco virtual do convidado (VRAM, heap linear da FCRAM); 0 se nao visivel
uint32_t to_virtual(uint32_t paddr);
// ponteiro do host para `size` bytes num endereco fisico, ou nulo se algo nao esta mapeado
uint8_t *phys(uint32_t paddr, uint32_t size);

// Teste 13: escritas do host na VRAM (endereco virtual ou fisico; fora da VRAM nao faz nada)
void vram_written(uint32_t addr, uint32_t size);
// paginas de [paddr, paddr+size) da VRAM escritas depois do carimbo `seen`: faixa [lo, hi) relativa a paddr (vazia
// se nada mudou) e o carimbo atual em `now`; false se a faixa nao e da VRAM
bool vram_changes(uint32_t paddr, uint32_t size, uint32_t seen, uint32_t *now, uint32_t *lo, uint32_t *hi);

// comandos GX do gsp::Gpu (enderecos virtuais ou fisicos). Teste 18: `copy`, se dado, e a copia do primeiro trecho
// da lista feita no envio (a fila GX paralela le a lista depois que o jogo ja seguiu); os saltos leem a memoria
void run_command_list(uint32_t addr, uint32_t size, const uint8_t *copy = 0);
void display_transfer(uint32_t in, uint32_t out, uint32_t in_dims, uint32_t out_dims, uint32_t flags);
void texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line, uint32_t flags);

// le um framebuffer das telas (por coluna, como as telas varrem) em `out` como ARGB de 32 bits na ordem do host
// (0xAARRGGBB), por linha, `width` x 240. `addr` pode ser virtual ou fisico.
void read_lcd(uint32_t addr, uint32_t stride, uint32_t format, int width, uint32_t *out);

// tempo gasto por etapa (ns), para o log de desempenho
struct Timing {
    int64_t commands, raster, transfer, vertices, vertex_count, lists, setup, shade, draws;
    int64_t gpu_vertices;  // vertices sombreados na GPU (Etapa 5)
    // Teste 18: palavras escritas nos registradores (todas, das LUTs de iluminacao, das constantes do vertex shader)
    int64_t words, lut_words, float_words;
    int64_t record;  // gravacao do desenho no lote (add_shaded: estado, indices, constantes)
};
Timing take_timing();

}  // namespace pica
