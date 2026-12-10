#pragma once
// Caminho de GPU do PICA200 (Etapa 4, Documentation\ETAPA4_GPU_XENOS.md): os triangulos ja sombreados e recortados
// pela CPU sao desenhados pela GPU (D3D9 do Xbox 360; D3D9 do PC para verificacao). Logica de superficies, texturas
// e lotes adaptada de runtime/src/video/gpu/gpu.cpp do Clockwork (MIT, (c) 2026 watchmakerers).
//
// Duas threads: a do jogo grava os desenhos de uma lista de comandos num lote e espera; a dona do dispositivo D3D
// (a do frontend) executa o lote, devolve imagens para a memoria do jogo quando pedido e apresenta as telas.
#include "internal.h"

namespace pica {
namespace gpu {

// ---- lado do frontend (thread dona do dispositivo) ----
// liga o caminho de GPU com o dispositivo D3D9 (IDirect3DDevice9*); chamado na thread dona
bool init(void *device);
// evento sinalizado quando ha trabalho para a thread dona
#if defined(_PS3)
void *work_event();
#else
HANDLE work_event();
#endif
// executa o trabalho pendente (na thread dona); devolve se havia algo
bool service();
// o frontend apresentou (Xbox: a EDRAM pode ter sido apagada)
void presented();
// mede filas e tempos (log a cada ~5 s)
void report(double seconds);

// ---- lado do jogo ----
bool active();
// chamados pelo raster.cpp: o estado vem dos registradores; os triangulos ja recortados no espaco de recorte
void begin_draw();
void triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2);
// malha indexada: cada vertice unico projetado uma vez (nas faixas, em paralelo) e os triangulos por indices
struct MeshVertex {
    float g[24];
    float sx, sy;
    uint32_t outside;  // planos de recorte que o vertice viola
};
void mesh_vertex(const Vertex &v, MeshVertex &m);
void add_mesh(const MeshVertex *m, const Vertex *full, uint32_t count, const uint32_t *tri, uint32_t ntri);
// Etapa 5, vertex shader do PICA na GPU: id do programa compilado para (programa achatado, entradas/saidas);
// 0 = nao da (fica na CPU). Compila na primeira vez (thread do jogo)
uint32_t gpu_program(const FlatProgram *p, const VsLayout &l);
// desenho com o vertex shader na GPU: `inputs` float4 por vertice, triangulos por indices; devolve onde gravar os
// `count` vertices (nulo = desenho ignorado)
// `fixed`: as 16 entradas pela posicao (so as fixas importam), para c99-c114
float *add_shaded(uint32_t program, uint32_t inputs, uint32_t count, const uint32_t *tri, uint32_t ntri,
                  const Vec4 *fixed);
bool skipping();
float *raw_base();  // Teste 13: inicio do buffer de vertices crus do lote em gravacao (muda quando cresce)
void end_draw();
void flush();  // fim da lista de comandos: executa o lote e espera
// operacoes do GX
void memory_filled(uint32_t start, uint32_t end, uint32_t value, uint32_t control);
// a CPU vai ler [addr, addr+size): imagens mais novas na GPU voltam para a memoria do jogo antes
void before_cpu_read(uint32_t addr, uint32_t size);
// transferencia de tela feita na propria GPU (como o lcd_frame do Clockwork/NSMB2 Recompiled): true = feita, a
// memoria de saida nao e atualizada; false = nao se aplica, a CPU faz
bool display_transfer(uint32_t in, uint32_t out, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h,
                      uint32_t flags);
// o framebuffer de tela `addr` mostra uma imagem da GPU? (id da imagem e linha inicial)
bool lcd_source(uint32_t addr, uint32_t stride, uint32_t *id, uint32_t *row0);
// thread do D3D: a textura (IDirect3DTexture9*) da imagem `id` e o tamanho dela no 3DS; `k` = escala da textura
void *lcd_texture(uint32_t id, uint32_t *w, uint32_t *h, uint32_t *k = 0);
// a tela em ARGB, girada (capturas do PC); espera
void read_lcd(uint32_t id, uint32_t row0, int width, uint32_t *out);

}  // namespace gpu
}  // namespace pica
