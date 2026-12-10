// Caminho de GPU do PICA200 (ver gpu.h e Documentation\ETAPA4_GPU_XENOS.md).
//
// Lado do jogo: cada desenho vira um DrawRec (estado decodificado dos registradores, chave do pixel shader, constantes)
// e os triangulos recortados viram vertices prontos para o D3D (posicao no espaco de recorte do alvo, atributos crus
// para interpolacao com perspectiva, e d*w / w para reconstruir a profundidade linear na tela). No fim da lista o lote
// vai para a thread dona do dispositivo, que desenha e responde.
//
// Lado da GPU: superficies por (endereco, largura, altura, formato) com render target proprio (no Xbox, na EDRAM, com
// copia persistente em textura via Resolve, porque a EDRAM nao sobrevive ao Present), recarga quando a memoria do jogo
// mudou (hash, como o Clockwork), devolucao para a memoria do jogo quando a CPU ou o GX vao ler, cache de texturas por
// hash, pixel shaders gerados por configuracao.
#include "../core/diag.h"
#include "gpu.h"
#include "gpu_shader.h"
#include "pica.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../core/os.h"
#include "../hle/service.h"

#if defined(_XBOX)
#include <d3dx9.h>
#include <xgraphics.h>
#include <PPCIntrinsics.h>
#else
#include <d3d9.h>
#include <d3dcompiler.h>
#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "d3dcompiler.lib")
#endif

namespace pica {

void decode_texture_argb(const Texture &t, uint32_t *out, uint32_t pitch_pixels);
void decode_texture_tile_argb(const Texture &t, uint32_t tx, uint32_t ty, uint32_t *out, uint32_t pitch_pixels);

namespace gpu {
namespace {

// ======================================================================= dados do lote

struct GpuVertex {
    float pos[4], color[4], tc01[4], tc2w[4], quat[4], view[4];
};

struct TexBind {
    uint32_t addr, width, height, format;
    uint8_t mag_linear, min_linear, wrap_s, wrap_t;
};

struct DrawRec {
    uint32_t color_addr, depth_addr, width, height, color_format, depth_format;
    bool color_on, depth_on;
    bool blend;
    uint32_t blend_cfg, blend_color, logic, write_mask;
    bool depth_test, depth_write;
    uint32_t depth_func;
    bool stencil;
    uint32_t stencil_func, stencil_ops;
    uint8_t stencil_ref, stencil_mask, stencil_write;
    uint32_t scissor;
    int sx0, sy0, sx1, sy1;
    TexBind tex[3];
    ShaderKey key;
    float consts[PC_COUNT][4];
    int lut;  // indice do retrato das LUTs no lote (-1 = nao usa)
    uint32_t first, count;    // vertices do desenho no lote
    uint32_t ifirst, icount;  // indices (16 bits, relativos a `first`), de 3 em 3
    // Etapa 5 (vs != 0): vertex shader na GPU; vertices crus em `raw` (inputs float4 cada), `first` sem uso
    uint32_t vs, inputs, raw_first, cull;
    int uni;         // retrato das constantes do PICA no lote
    float vsk[8];    // c97 (tela) e c98 (profundidade)
    float vp[4];     // viewport em pixels (x0, y0, x1, y1), y para cima: recorte por tesoura
    float fixedv[16][4];  // entradas fixas (c99-c114)
};

const size_t LUT_FLOATS = size_t(LUT_ROWS) * 512;  // um retrato: 25 linhas de 256 x (valor, diferenca)
// Teste 13: deposito dos retratos convertidos, pela chave de conteudo. So o lado do jogo escreve, e cada entrada fica
// pronta antes do lote que a usa entrar na fila (com trava); nunca e apagada. Cheio, o retrato vai no proprio lote
const uint32_t LUT_STORE = 192;
const float *g_lut_store[LUT_STORE];
struct Batch {
    std::vector<DrawRec> draws;
    std::vector<GpuVertex> verts;
    std::vector<uint16_t> indices;
    // Teste 13: retratos das LUTs em sequencia (LUT_FLOATS cada) e a chave de conteudo de cada um; o vetor guarda a
    // capacidade entre lotes (antes: um vetor novo de 51 KB por retrato, ~5.000 por segundo no mapa)
    std::vector<float> luts;
    std::vector<uint64_t> lut_keys;
    std::vector<uint32_t> lut_refs;  // bit 31: indice no deposito global (g_lut_store); senao, retrato em `luts`
    // atributos crus dos desenhos com vertex shader na GPU (sem zerar ao crescer: sao todos escritos)
    struct Raw {
        float *p;
        size_t n, cap;
        Raw() : p(nullptr), n(0), cap(0) {}
        float *grow(size_t more) {
            if (n + more > cap) {
                size_t c = std::max(n + more, cap * 2 + 65536);
                float *q = (float *)realloc(p, c * sizeof(float));
                if (!q) fatal("gpu: sem memoria para os vertices do lote");
                p = q, cap = c;
            }
            float *r = p + n;
            n += more;
            return r;
        }
    } raw;
    std::vector<float> uniforms;            // retratos de 96 float4
};

// estado do desenho em gravacao (lado do jogo)
struct Recording {
    DrawRec d;
    bool skip;
    float half_w, half_h, vx, vy, depth_scale, depth_offset;
    uint32_t cull;
    uint32_t lut_version;  // versao das LUTs ja retratada no lote
    uint32_t fog_version;
    int lut_index;
    uint32_t uni_version;  // idem para as constantes do vertex shader
    int uni_index;
} rec;
Batch *recording = nullptr;
bool g_active = false;

// ======================================================================= trabalho entre threads

enum JobType { JOB_NONE, JOB_BATCH, JOB_READBACK, JOB_FILL, JOB_LCD_COPY, JOB_LCD_READ };
struct Job {
    JobType type;
    Batch *batch;
    uint32_t addr, size, value, control;
    uint32_t width, height, format, row0, rows, flip, id;  // transferencia de tela
    uint32_t *out;                                           // leitura de tela (PC)
    bool wait;  // o jogo espera o fim deste (leituras); lotes e limpezas vao na fila sem esperar
};
os::Mutex *queue_lock = nullptr, *wait_lock = nullptr;
HANDLE job_event = NULL, done_event = NULL;
std::deque<Job> jobs;
std::vector<Batch *> free_batches;

// medidas por tipo de trabalho: espera vista pelo jogo e tempo de execucao na thread do D3D
int64_t wait_ns[6], run_ns[6];
// partes de um lote na thread do D3D (ns acumulados desde o ultimo relatorio)
int64_t part_prepare = 0, part_textures = 0, part_draw = 0, part_resolve = 0;
uint32_t job_count[6];

HANDLE progress_event = NULL;  // sinalizado a cada trabalho terminado (limite da fila)
volatile LONG pending_batches = 0;
uint32_t queue_peak = 0;

void push(const Job &j) {
    // limite da fila: com a thread do D3D atrasada, o jogo espera em vez de acumular lotes sem fim (no teste 03b a
    // thread do D3D estava ocupada ~900 ms/s; fila sem limite = memoria crescendo, hipotese para o congelamento)
    if (j.type == JOB_BATCH) {
        if (pending_batches >= 6) diag::set("gpu: fila cheia, esperando a thread do D3D", (uint32_t)pending_batches);
        while (pending_batches >= 6) WaitForSingleObject(progress_event, 20);
        InterlockedIncrement(&pending_batches);
    }
    os::Lock lk(*queue_lock);
    jobs.push_back(j);
    job_count[j.type]++;
    if (jobs.size() > queue_peak) queue_peak = uint32_t(jobs.size());
    SetEvent(job_event);
}

// poe na fila e espera ele (e tudo antes dele) terminar
void submit_wait(Job j) {
    os::Lock w(*wait_lock);
    uint64_t t0 = os::now_ns();
    j.wait = true;
    push(j);
    diag::set("gpu: esperando a thread do D3D", j.type);
    WaitForSingleObject(done_event, INFINITE);
    diag::set("gpu: espera atendida", j.type);
    wait_ns[j.type] += int64_t(os::now_ns() - t0);
}

Batch *new_batch() {
    os::Lock lk(*queue_lock);
    if (free_batches.empty()) return new Batch;
    Batch *b = free_batches.back();
    free_batches.pop_back();
    return b;
}

// regioes que a GPU desenhou e a memoria do jogo ainda nao tem (lado do jogo): so elas pedem devolucao
struct Range {
    uint32_t addr, size;
    bool dirty, depth;
    uint32_t width, height, format;
};
// framebuffers de tela que recebem a imagem direto da GPU (transferencia feita la): endereco -> imagem
struct LcdOut {
    uint32_t out, bytes, row_bytes, id;
};
std::vector<LcdOut> lcd_outs;
std::vector<Range> ranges;
os::Mutex *range_lock = nullptr;

// ======================================================================= lado da GPU

IDirect3DDevice9 *dev = nullptr;
IDirect3DVertexShader9 *vs_draw = nullptr, *vs_copy = nullptr;
IDirect3DPixelShader9 *ps_copy = nullptr, *ps_depth = nullptr;
IDirect3DVertexDeclaration9 *decl_draw = nullptr, *decl_copy = nullptr;
// anel de texturas de LUT: no Xbox, LockRect numa textura que a GPU ainda vai ler espera a GPU (XDK, LockRect); com
// uma textura so, cada lote esperava o desenho anterior (e o Present atras dele)
// Teste 13: texturas das LUTs guardadas pelo conteudo (chave), as menos usadas sao reaproveitadas. Antes: anel de 8
// reenviado a cada troca de retrato (~5.000 por segundo no mapa, e o LockRect esperava a GPU largar a textura)
const int LUT_CACHE = 48;
struct LutSlot {
    IDirect3DTexture9 *tex;
    uint64_t key;
    uint32_t used;
};
LutSlot lut_cache[LUT_CACHE];
uint32_t lut_clock = 0, lut_sends = 0;
IDirect3DTexture9 *lut_tex = nullptr;
int lut_uploaded = -2;
const Batch *lut_batch = nullptr;
std::map<std::string, IDirect3DPixelShader9 *> shaders;
uint32_t shaders_compiled = 0;
// Etapa 5: vertex shaders gerados dos programas do PICA. A thread do jogo compila (D3DX nao precisa do dispositivo) e
// publica a entrada antes de mandar o lote; a do D3D cria o shader no primeiro uso
struct VsProgram {
    std::vector<uint8_t> code;
    IDirect3DVertexShader9 *vs;
};
const uint32_t MAX_VS_PROGRAMS = 1024;
VsProgram *vs_programs[MAX_VS_PROGRAMS];
uint32_t vs_program_count = 0;
IDirect3DVertexDeclaration9 *decl_raw[17] = {nullptr};
int uni_uploaded = -2;
const Batch *uni_batch = nullptr;

// hash de memoria do jogo (superficies e texturas): 4 acumuladores de 32 bits independentes (estilo xxHash32), palavras
// lidas inteiras. A versao anterior (uma multiplicacao de 64 bits em cadeia por palavra, bytes montados um a um) custava
// ~0,4 ms por tela de 256x416 no Xenon e era chamada a cada desenho (teste 04: ~900 ms/s na thread do D3D)
static inline uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
uint64_t hash_bytes(const uint8_t *p, size_t n) {
    const uint32_t P1 = 2654435761u, P2 = 2246822519u, P3 = 3266489917u;
    uint32_t a = 0x24234428u /* P1 + P2 */, b = P2, c = 0, d = 0u - P1;
    size_t i = 0;
    if ((uintptr_t(p) & 3) == 0) {
        const uint32_t *w = (const uint32_t *)p;
#if defined(_XBOX)
        // Teste 13: o Xenon e em ordem e para a cada falta de cache (~600 ciclos); busca antecipada de 512 bytes
        for (; i + 128 <= n; i += 128) {
            __dcbt(512, w);
            for (int k = 0; k < 8; k++, w += 4) {
                a = rotl32(a + w[0] * P2, 13) * P1;
                b = rotl32(b + w[1] * P2, 13) * P1;
                c = rotl32(c + w[2] * P2, 13) * P1;
                d = rotl32(d + w[3] * P2, 13) * P1;
            }
        }
#endif
        for (; i + 16 <= n; i += 16, w += 4) {
            a = rotl32(a + w[0] * P2, 13) * P1;
            b = rotl32(b + w[1] * P2, 13) * P1;
            c = rotl32(c + w[2] * P2, 13) * P1;
            d = rotl32(d + w[3] * P2, 13) * P1;
        }
    }
    uint32_t h = rotl32(a, 1) + rotl32(b, 7) + rotl32(c, 12) + rotl32(d, 18) + uint32_t(n);
    uint32_t h2 = a ^ (b * P3) ^ rotl32(c, 5) ^ (d * P2);
    for (; i < n; i++) h = rotl32(h + p[i] * 374761393u, 11) * P1;
    h ^= h >> 15, h *= P2, h ^= h >> 13, h *= P3, h ^= h >> 16;
    return (uint64_t(h2) << 32) | h;
}

// Teste 14 (NSMB2-19): cache de shaders compilados em disco (pasta shadercache dos dados). No console cada vertex
// shader do PICA levava 0,1 a 4 s para compilar (teste 13: 46 programas, 27,8 s, cada um uma "agarradinha" na primeira
// vez que o objeto aparece). O arquivo guarda o codigo-fonte inteiro e e conferido byte a byte: nunca troca por colisao.
// Teste: nsmb2_vs_noopt.txt na pasta dos dados compila os vertex shaders do PICA sem otimizacao do HLSL (Xbox)
struct ShaderCacheStats {
    uint32_t loaded, compiled, written;
    uint64_t load_ns, compile_ns;
};
ShaderCacheStats shader_cache = {0, 0, 0, 0, 0};
os::Mutex *shader_cache_lock = nullptr;  // vertex shaders na thread da lista, pixel shaders na do D3D

DWORD compile_flags(const char *profile) {
#if defined(_XBOX)
    static int noopt = -1;
    if (noopt < 0) {
        std::vector<uint8_t> flag;
        noopt = os::read_file(os::join(os::data_dir(), "nsmb2_vs_noopt.txt"), flag) ? 1 : 0;
        if (noopt) LOG("gpu: vertex shaders do PICA sem otimizacao do HLSL (pedido)");
    }
    return noopt && strcmp(profile, "vs_3_0") == 0 ? D3DXSHADER_SKIPOPTIMIZATION : 0;
#else
    (void)profile;
    return 0;
#endif
}

std::string shader_cache_path(const char *profile, DWORD flags, const char *src, size_t n) {
    char name[64];
    uint64_t h = hash_bytes((const uint8_t *)src, n);
    _snprintf(name, sizeof(name), "%s_%08x_%08x%08x.bin", profile, unsigned(flags), uint32_t(h >> 32), uint32_t(h));
    name[sizeof(name) - 1] = 0;
    return os::join(os::join(os::data_dir(), "shadercache"), name);
}

bool compile_now(const char *src, const char *profile, DWORD flags, std::vector<uint8_t> &out);

bool compile(const char *src, const char *profile, std::vector<uint8_t> &out) {
    static const char MAGIC[8] = {'N', 'S', 'M', 'B', '2', 'S', 'C', '1'};
    DWORD flags = compile_flags(profile);
    size_t n = strlen(src);
    std::string path = shader_cache_path(profile, flags, src, n);
    uint64_t t0 = os::now_ns();
    std::vector<uint8_t> file;
    if (os::read_file(path, file) && file.size() > 16 + n && memcmp(&file[0], MAGIC, 8) == 0) {
        uint32_t len = uint32_t(file[8]) | uint32_t(file[9]) << 8 | uint32_t(file[10]) << 16 | uint32_t(file[11]) << 24;
        if (len == n && memcmp(&file[16], src, n) == 0) {
            out.assign(file.begin() + 16 + n, file.end());
            os::Lock lk(*shader_cache_lock);
            shader_cache.loaded++, shader_cache.load_ns += os::now_ns() - t0;
            return true;
        }
    }
    if (!compile_now(src, profile, flags, out)) return false;
    uint64_t t1 = os::now_ns();
    file.resize(16);
    memcpy(&file[0], MAGIC, 8);
    for (int i = 0; i < 4; i++) file[8 + i] = uint8_t(n >> (8 * i));
    for (int i = 12; i < 16; i++) file[i] = 0;
    file.insert(file.end(), src, src + n);
    file.insert(file.end(), out.begin(), out.end());
    os::Lock lk(*shader_cache_lock);
    static bool dir_ok = false;
    if (!dir_ok) dir_ok = os::make_dirs(os::join(os::data_dir(), "shadercache"));
    if (dir_ok && os::write_file(path, &file[0], file.size())) shader_cache.written++;
    shader_cache.compiled++, shader_cache.compile_ns += t1 - t0;
    return true;
}

bool compile_now(const char *src, const char *profile, DWORD flags, std::vector<uint8_t> &out) {
#if defined(_XBOX)
    LPD3DXBUFFER code = NULL, err = NULL;
    HRESULT hr = D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", profile, flags, &code, &err, NULL);
    if (FAILED(hr)) {
        LOG("gpu: shader %s falhou (%08X): %s", profile, (unsigned)hr, err ? (const char *)err->GetBufferPointer() : "");
        if (err) err->Release();
        return false;
    }
    out.assign((const uint8_t *)code->GetBufferPointer(), (const uint8_t *)code->GetBufferPointer() + code->GetBufferSize());
    code->Release();
    if (err) err->Release();
#else
    (void)flags;
    ID3DBlob *code = NULL, *err = NULL;
    // vertex shaders do PICA: nivel padrao (O3 levava 1,2-1,6 s por programa com desvios, O1 ~50-110 ms, mesmo tamanho)
    UINT level = strcmp(profile, "vs_3_0") == 0 ? D3DCOMPILE_OPTIMIZATION_LEVEL1 : D3DCOMPILE_OPTIMIZATION_LEVEL3;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, "main", profile, level, 0, &code, &err);
    if (FAILED(hr)) {
        LOG("gpu: shader %s falhou (%08X): %s", profile, (unsigned)hr, err ? (const char *)err->GetBufferPointer() : "");
        if (err) err->Release();
        return false;
    }
    out.assign((const uint8_t *)code->GetBufferPointer(), (const uint8_t *)code->GetBufferPointer() + code->GetBufferSize());
    code->Release();
    if (err) err->Release();
#endif
    return true;
}

IDirect3DPixelShader9 *pixel_shader_for(const ShaderKey &k) {
    std::string key((const char *)&k, sizeof(k));
    std::map<std::string, IDirect3DPixelShader9 *>::iterator it = shaders.find(key);
    if (it != shaders.end()) return it->second;
    std::string src = pixel_shader(k);
    std::vector<uint8_t> code;
    IDirect3DPixelShader9 *ps = nullptr;
    uint64_t t0 = os::now_ns();
    if (compile(src.c_str(), "ps_3_0", code)) dev->CreatePixelShader((const DWORD *)&code[0], &ps);
    shaders_compiled++;
    if (shaders_compiled <= 64 || shaders_compiled % 64 == 0)
        LOG("gpu: pixel shader %u compilado em %.1f ms (%u estagios, luz %u, neblina %u)", shaders_compiled,
            (os::now_ns() - t0) / 1e6, k.tev_count, k.lighting ? k.light_count : 0, k.fog);
    if (!ps) LOG("gpu: shader rejeitado:\n%s", src.c_str());
    shaders[key] = ps;
    return ps;
}

// ---- superficies ----

struct Surface {
    uint32_t addr, width, height, format;
    bool depth;
    IDirect3DSurface9 *target;    // render target ou depth-stencil
    IDirect3DTexture9 *copy;      // copia persistente (Xbox: destino do Resolve; PC: o proprio render target)
    IDirect3DTexture9 *staging;   // para recarregar a partir da memoria do jogo
#if !defined(_XBOX)
    IDirect3DSurface9 *readback;  // PC: memoria do sistema para GetRenderTargetData
#endif
    uint64_t sync_hash;  // memoria do jogo quando ela e a GPU concordaram pela ultima vez
    bool gpu_newer;      // a GPU desenhou depois da ultima devolucao
    bool in_target;      // o render target tem o conteudo atual (Xbox: some depois do Present)
    bool copy_stale;     // o render target e mais novo que a copia (Xbox: precisa de Resolve)
    bool ever;           // ja foi usado (para distinguir o primeiro uso da EDRAM perdida)
    uint32_t checked;    // lote em que a memoria do jogo ja foi conferida (uma conferencia por lote)
    uint32_t vram_seen;  // Teste 13: carimbo da VRAM da ultima conferencia
    uint32_t skips;      // conferencias puladas (a cada 32 confere mesmo assim)
    uint32_t k;          // Teste 17: escala da resolucao interna (alvos do tamanho da tela; os pequenos ficam em 1)
#if defined(_XBOX)
    uint32_t edram_base, edram_tiles;  // lugar na EDRAM (pode dividir espaco com outra superficie)
#endif
    uint32_t sw() const { return width * k; }   // tamanho de verdade do alvo no D3D
    uint32_t sh() const { return height * k; }
    uint32_t bpp() const { return depth ? (format == 0 ? 2 : format == 3 ? 4 : 3) : fb_bpp(format); }
    uint32_t bytes() const { return width * height * bpp(); }
};
std::vector<Surface *> surfaces;
uint32_t batch_serial = 0;  // conta os lotes executados (conferencias de memoria uma vez por lote)
// Teste 17: resolucao interna. Os alvos do tamanho da tela (256x416 e 256x320, onde o jogo desenha as duas telas)
// sao desenhados `g_scale` vezes maiores, e as imagens de tela tambem; o frontend recebe os tamanhos do 3DS e so
// estica menos. Os alvos pequenos (128x128 e menores) viram textura e voltam para a memoria do jogo: ficam em 1
uint32_t g_scale = 1;
uint32_t scale_for(uint32_t w, uint32_t h) { return w >= 240 && h >= 240 ? g_scale : 1; }
#if defined(_XBOX)
// EDRAM: 2048 ladrilhos de 5120 bytes. Com a escala os alvos nao cabem todos ao mesmo tempo: cada um tem um lugar fixo
// (o par cor/profundidade do mesmo tamanho nunca divide espaco) e, antes de desenhar num lugar, quem estava ali e
// guardado na copia persistente e marcado fora da EDRAM; volta da copia quando for usado de novo (como depois do
// Present). O back buffer so e usado no draw() do frontend, na mesma thread e depois dos lotes
const uint32_t EDRAM_TILES = 2048;
uint32_t edram_next = 0;  // proximo ladrilho livre
uint32_t edram_evictions = 0;
uint32_t lcd_edram_base = 0;  // as imagens de tela so passam pela EDRAM na copia: dividem um lugar so
struct Surface;
void edram_claim(uint32_t base, uint32_t tiles, Surface *self, Surface *keep);
#endif
void claim(Surface *s, Surface *keep);
IDirect3DSurface9 *bound_color = nullptr, *bound_depth = nullptr;

// Teste 13: conferencia das escritas na VRAM. NSMB2_TEX_CHECK (PC) confere sempre; no console 1 em 32 das conferencias
// puladas e feita mesmo assim, e o relatorio conta as mudancas que nenhum carimbo avisou (escrita da CPU na VRAM)
#if defined(_XBOX)
const bool g_tex_check = false;
#else
const bool g_tex_check = getenv("NSMB2_TEX_CHECK") != nullptr;
#endif
struct VramStats {
    uint32_t tex_skips, tex_checks, surf_skips, surf_checks, unknown;
};
VramStats vram_stats = {0, 0, 0, 0, 0};
void vram_unknown_write(const char *what, uint32_t addr, uint32_t w, uint32_t h) {
    vram_stats.unknown++;
    static int logged = 0;
    if (logged++ < 16) LOG("gpu: %s %08x %ux%u mudou na VRAM sem escrita conhecida (CPU?)", what, addr, w, h);
}

uint64_t guest_hash(const Surface &s) {
    const uint8_t *g = phys(s.addr, s.bytes());
    return g ? hash_bytes(g, s.bytes()) : 0;
}

#if defined(_XBOX)
// lugar para `tiles` ladrilhos a partir do proximo livre (volta ao inicio no fim), fora de `avoid`
uint32_t edram_alloc(uint32_t tiles, const Surface *avoid, bool advance) {
    uint32_t base = edram_next;
    if (base + tiles > EDRAM_TILES) base = 0;
    if (avoid && base < avoid->edram_base + avoid->edram_tiles && avoid->edram_base < base + tiles) {
        base = avoid->edram_base + avoid->edram_tiles;
        if (base + tiles > EDRAM_TILES) base = 0;
    }
    if (advance) edram_next = base + tiles;
    return base;
}
#endif

Surface *find_surface(uint32_t addr, uint32_t w, uint32_t h, uint32_t format, bool depth, bool create) {
    for (size_t i = 0; i < surfaces.size(); i++) {
        Surface *s = surfaces[i];
        if (s->addr == addr && s->width == w && s->height == h && s->format == format && s->depth == depth) return s;
    }
    if (!create) return nullptr;
    Surface *s = new Surface;
    memset(s, 0, sizeof(*s));
    s->addr = addr, s->width = w, s->height = h, s->format = format, s->depth = depth;
    s->k = scale_for(w, h);
    UINT W = s->sw(), H = s->sh();  // alvo, copia e leitura na escala; a recarga (staging) no tamanho do 3DS
    HRESULT hr;
#if defined(_XBOX)
    D3DFORMAT f = depth ? D3DFMT_D24S8 : D3DFMT_A8R8G8B8;
    UINT tiles = XGSurfaceSize(W, H, f, D3DMULTISAMPLE_NONE);
    const Surface *pair = nullptr;
    for (size_t i = 0; i < surfaces.size(); i++)
        if (surfaces[i]->width == w && surfaces[i]->height == h && surfaces[i]->depth != depth) pair = surfaces[i];
    s->edram_base = edram_alloc(tiles, pair, true);
    s->edram_tiles = tiles;
    D3DSURFACE_PARAMETERS sp;
    memset(&sp, 0, sizeof(sp));
    sp.Base = s->edram_base;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    if (depth) {
        hr = dev->CreateDepthStencilSurface(W, H, f, D3DMULTISAMPLE_NONE, 0, FALSE, &s->target, &sp);
        // copia persistente da profundidade (Resolve de D24S8; lida no pixel shader, como na amostra de shadow maps
        // do XDK) para voltar a EDRAM depois do Present
        if (SUCCEEDED(hr)) hr = dev->CreateTexture(W, H, 1, 0, D3DFMT_D24S8, 0, &s->copy, NULL);
    }
    else {
        hr = dev->CreateRenderTarget(W, H, f, D3DMULTISAMPLE_NONE, 0, FALSE, &s->target, &sp);
        if (SUCCEEDED(hr)) hr = dev->CreateTexture(W, H, 1, 0, D3DFMT_A8R8G8B8, 0, &s->copy, NULL);
        if (SUCCEEDED(hr)) hr = dev->CreateTexture(w, h, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &s->staging, NULL);
    }
#else
    if (depth) {
        hr = dev->CreateDepthStencilSurface(W, H, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &s->target, NULL);
    } else {
        hr = dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->copy, NULL);
        if (SUCCEEDED(hr)) hr = s->copy->GetSurfaceLevel(0, &s->target);
        if (SUCCEEDED(hr)) hr = dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &s->staging, NULL);
        if (SUCCEEDED(hr))
            hr = dev->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &s->readback, NULL);
    }
#endif
    if (FAILED(hr)) fatal("gpu: superficie %ux%u (%s) nao foi criada (%08X)", W, H, depth ? "profundidade" : "cor", (unsigned)hr);
#if defined(_XBOX)
    LOG("gpu: superficie %s %08x %ux%u formato %u, escala %u (%ux%u), EDRAM %u+%u", depth ? "de profundidade" : "de cor",
        addr, w, h, format, s->k, W, H, s->edram_base, s->edram_tiles);
#else
    LOG("gpu: superficie %s %08x %ux%u formato %u, escala %u (%ux%u)", depth ? "de profundidade" : "de cor", addr, w, h,
        format, s->k, W, H);
#endif
    surfaces.push_back(s);
    return s;
}

void bind(Surface *color, Surface *depth) {
    IDirect3DSurface9 *c = color ? color->target : nullptr, *d = depth ? depth->target : nullptr;
    if (c != bound_color) {
        dev->SetRenderTarget(0, c);
        bound_color = c;
    }
    if (d != bound_depth) {
        dev->SetDepthStencilSurface(d);
        bound_depth = d;
    }
}

// quad de tela cheia com a textura `t` (copia sem filtro) no alvo ligado
void draw_copy(IDirect3DBaseTexture9 *t, uint32_t w, uint32_t h, float v0 = 0.0f, float v1 = 1.0f) {
    D3DVIEWPORT9 vp = {0, 0, w, h, 0.0f, 1.0f};  // Teste 17: o alvo inteiro (o viewport do ultimo desenho pode ser outro)
    dev->SetViewport(&vp);
    float hx = -1.0f / float(w), hy = 1.0f / float(h);
    float v[4][4] = {{-1 + hx, 1 + hy, 0, v0}, {1 + hx, 1 + hy, 1, v0}, {-1 + hx, -1 + hy, 0, v1}, {1 + hx, -1 + hy, 1, v1}};
    struct V {
        float x, y, z, w, u, vv;
    } q[4];
    for (int i = 0; i < 4; i++) q[i].x = v[i][0], q[i].y = v[i][1], q[i].z = 0.5f, q[i].w = 1, q[i].u = v[i][2], q[i].vv = v[i][3];
    dev->SetVertexDeclaration(decl_copy);
    dev->SetVertexShader(vs_copy);
    dev->SetPixelShader(ps_copy);
    dev->SetTexture(0, t);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
}

// memoria do jogo -> imagem ARGB da superficie (linhas na ordem da memoria)
void guest_to_argb(const Surface &s, uint32_t *out, uint32_t pitch_pixels) {
    const uint8_t *g = phys(s.addr, s.bytes());
    uint32_t bpp = s.bpp();
    for (uint32_t y = 0; y < s.height; y++)
        for (uint32_t x = 0; x < s.width; x++) {
            Rgba c = g ? fb_decode(s.format, g + tiled_index(x, y, s.width) * bpp) : rgba(0, 0, 0, 0);
            out[y * pitch_pixels + x] = (uint32_t(c.a) << 24) | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | c.b;
        }
}

// carrega a superficie de cor com o conteudo da memoria do jogo
void reload(Surface *s) {
    D3DLOCKED_RECT lr;
    if (FAILED(s->staging->LockRect(0, &lr, NULL, 0))) return;
    guest_to_argb(*s, (uint32_t *)lr.pBits, uint32_t(lr.Pitch / 4));
    s->staging->UnlockRect(0);
    claim(s, nullptr);
    bind(s, nullptr);
    draw_copy(s->staging, s->sw(), s->sh());  // a imagem do 3DS esticada para a escala
    s->in_target = true;
    s->copy_stale = true;
    s->gpu_newer = false;
    s->sync_hash = guest_hash(*s);
}

// copia o render target para a copia persistente (Xbox: Resolve)
void resolve(Surface *s) {
    if (!s->copy_stale) return;
#if defined(_XBOX)
    if (!s->in_target) {  // fora da EDRAM: a copia ja tem o conteudo (guardado antes de sair)
        s->copy_stale = false;
        return;
    }
    if (s->depth) {
        if (!s->copy) return;
        IDirect3DSurface9 *prev = bound_depth;
        if (bound_depth != s->target) dev->SetDepthStencilSurface(s->target);
        dev->Resolve(D3DRESOLVE_DEPTHSTENCIL, NULL, s->copy, NULL, 0, 0, NULL, 0, 0, NULL);
        if (prev != s->target) dev->SetDepthStencilSurface(prev);
        s->copy_stale = false;
        return;
    }
    IDirect3DSurface9 *prev = bound_color;
    if (bound_color != s->target) dev->SetRenderTarget(0, s->target);
    dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, s->copy, NULL, 0, 0, NULL, 0, 0, NULL);
    if (prev != s->target) {
        dev->SetRenderTarget(0, prev);
    }
#endif
    s->copy_stale = false;
}

// Teste 16 (NSMB2-21): devolucoes canceladas porque a CPU escreveu por cima da superficie depois do ultimo desenho
uint32_t write_backs_dropped = 0;

#if defined(_XBOX)
// antes de desenhar em [base, base+tiles): quem estava ali (fora `self` e `keep`) vai para a copia e sai da EDRAM
void edram_claim(uint32_t base, uint32_t tiles, Surface *self, Surface *keep) {
    for (size_t i = 0; i < surfaces.size(); i++) {
        Surface *o = surfaces[i];
        if (o == self || o == keep || !o->in_target) continue;
        if (base < o->edram_base + o->edram_tiles && o->edram_base < base + tiles) {
            resolve(o);
            o->in_target = false;
            edram_evictions++;
        }
    }
}
#endif

void claim(Surface *s, Surface *keep) {
#if defined(_XBOX)
    edram_claim(s->edram_base, s->edram_tiles, s, keep);
#else
    (void)s, (void)keep;
#endif
}

// devolve a imagem da GPU para a memoria do jogo
void write_back(Surface *s) {
    if (!s->gpu_newer || s->depth) return;
    uint8_t *g = phys(s->addr, s->bytes());
    if (!g) return;
    // Teste 16 (NSMB2-21): antes de cada desenho a memoria e conferida (prepare) e sync_hash e o conteudo que a GPU e a
    // memoria tinham em comum. Se agora a memoria e outra, a CPU escreveu nela DEPOIS do ultimo desenho: no 3DS essa
    // escrita fica por cima da imagem, entao vale a memoria e a imagem velha da GPU e descartada. Sem isso, ao sair da
    // Caca as Moedas um alvo de 128x128 abandonado (20b41b00) era devolvido por cima de um modelo recem-carregado no
    // mesmo lugar, e o jogo lia ponteiros 0xfff0fff0/0 e caia (leitura no endereco 0 em 0x1699c8)
    if (guest_hash(*s) != s->sync_hash) {
        s->gpu_newer = false;  // o proximo desenho nela confere a memoria e recarrega
        if (write_backs_dropped++ < 8)
            LOG("gpu: devolucao de %08x %ux%u cancelada: a CPU escreveu por cima depois do ultimo desenho (vale a memoria)",
                s->addr, s->width, s->height);
        return;
    }
    // Teste 17: a imagem esta na escala k; volta para a memoria o pixel do centro de cada bloco k x k
    const uint32_t k = s->k, W = s->sw(), H = s->sh();
    std::vector<uint32_t> big(size_t(W) * H);
#if defined(_XBOX)
    resolve(s);
    D3DLOCKED_RECT lr;
    if (FAILED(s->copy->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
    XGUntileTextureLevel(W, H, 0, XGGetGpuFormat(D3DFMT_A8R8G8B8), 0, &big[0], W * 4, NULL, lr.pBits, NULL);
    s->copy->UnlockRect(0);
#else
    HRESULT grt = dev->GetRenderTargetData(s->target, s->readback);
    if (FAILED(grt)) {
        LOG("gpu: GetRenderTargetData falhou (%08X)", (unsigned)grt);
        return;
    }
    D3DLOCKED_RECT lr;
    if (FAILED(s->readback->LockRect(&lr, NULL, D3DLOCK_READONLY))) return;
    for (uint32_t y = 0; y < H; y++) memcpy(&big[size_t(y) * W], (uint8_t *)lr.pBits + y * lr.Pitch, W * 4);
    s->readback->UnlockRect();
#endif
    std::vector<uint32_t> argb(size_t(s->width) * s->height);
    if (k == 1) {
        argb.swap(big);
    } else {
        for (uint32_t y = 0; y < s->height; y++)
            for (uint32_t x = 0; x < s->width; x++)
                argb[size_t(y) * s->width + x] = big[size_t(y * k + k / 2) * W + x * k + k / 2];
    }
    static int logged = 0;
    if (logged < 6) {  // diagnostico: o que voltou da GPU
        uint32_t lit = 0;
        for (size_t i = 0; i < argb.size(); i++) lit += (argb[i] & 0x00FFFFFF) != 0;
        LOG("gpu: devolucao %08x %ux%u: %u de %u pixels com cor", s->addr, s->width, s->height, lit, unsigned(argb.size()));
        logged++;
    }
    uint32_t bpp = s->bpp();
    for (uint32_t y = 0; y < s->height; y++)
        for (uint32_t x = 0; x < s->width; x++) {
            uint32_t p = argb[size_t(y) * s->width + x];
            fb_encode(s->format, rgba((p >> 16) & 0xFF, (p >> 8) & 0xFF, p & 0xFF, p >> 24), g + tiled_index(x, y, s->width) * bpp);
        }
    s->gpu_newer = false;
    s->sync_hash = guest_hash(*s);
    vram_written(s->addr, s->bytes());
}

// antes de desenhar: o render target precisa ter o conteudo atual
// reescreve a profundidade da EDRAM a partir da copia (alvo de cor ligado, cor sem escrita)
void restore_depth(Surface *s) {
    float hx = -1.0f / float(s->sw()), hy = 1.0f / float(s->sh());
    struct V {
        float x, y, z, w, u, v;
    } q[4] = {{-1 + hx, 1 + hy, 0.5f, 1, 0, 0}, {1 + hx, 1 + hy, 0.5f, 1, 1, 0},
              {-1 + hx, -1 + hy, 0.5f, 1, 0, 1}, {1 + hx, -1 + hy, 0.5f, 1, 1, 1}};
    dev->SetVertexDeclaration(decl_copy);
    dev->SetVertexShader(vs_copy);
    dev->SetPixelShader(ps_depth);
    dev->SetTexture(0, s->copy);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    D3DVIEWPORT9 vp = {0, 0, s->sw(), s->sh(), 0.0f, 1.0f};
    dev->SetViewport(&vp);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
    dev->SetTexture(0, NULL);
}

void prepare(Surface *s, Surface *keep = nullptr) {
    if (s->depth) {
        if (!s->in_target) {
            claim(s, keep);
            // primeiro uso: limpa; EDRAM perdida depois do Present (Xbox): volta da copia (o stencil volta limpo)
            dev->Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
            if (s->ever && s->copy && ps_depth) restore_depth(s);
            s->ever = true;
            s->in_target = true;
        }
        return;
    }
    if (s->checked != batch_serial) {
        s->checked = batch_serial;
        // Teste 13: na VRAM, so confere se alguma escrita do host carimbou as paginas (ou 1 vez em 32)
        uint32_t now = 0, lo = 0, hi = 0;
        bool vram = vram_changes(s->addr, s->bytes(), s->vram_seen, &now, &lo, &hi);
        bool clean = vram && lo == hi;
        bool verify = clean && (g_tex_check || (++s->skips & 31) == 0);
        if (clean && !verify) {
            vram_stats.surf_skips++;
        } else {
            if (vram) s->vram_seen = now;
            vram_stats.surf_checks++;
            uint64_t h = guest_hash(*s);
            if (h != s->sync_hash) {
                if (verify) vram_unknown_write("superficie", s->addr, s->width, s->height);
                reload(s);  // a CPU (ou o GX) mudou a memoria: vale a memoria
                return;
            }
        }
    }
    if (!s->in_target) {
        resolve(s);
        claim(s, keep);
        bind(s, nullptr);
        draw_copy(s->copy, s->sw(), s->sh());
        s->in_target = true;
    }
}

// ---- imagens de tela (transferencia feita na GPU, apresentadas direto pelo frontend) ----

struct LcdImage {
    IDirect3DTexture9 *tex;
    IDirect3DSurface9 *target;
#if !defined(_XBOX)
    IDirect3DSurface9 *readback;
#endif
    uint32_t w, h;  // no tamanho do 3DS (o frontend calcula a tela com eles)
    uint32_t k;     // Teste 17: a textura tem w*k x h*k
#if defined(_XBOX)
    uint32_t edram_base, edram_tiles;
#endif
};
std::map<uint32_t, LcdImage> lcd_images;

LcdImage *lcd_image(uint32_t id, uint32_t w, uint32_t h, uint32_t k) {
    LcdImage &img = lcd_images[id];
    if (img.tex) return &img;  // tamanho novo: reaproveita (raro); a copia usa o tamanho antigo
    img.w = w, img.h = h, img.k = k;
    const UINT W = w * k, H = h * k;
    HRESULT hr;
#if defined(_XBOX)
    UINT tiles = XGSurfaceSize(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE);
    // um lugar so para todas, no inicio (o lugar do back buffer, que o frontend so usa depois dos lotes): ate a escala
    // 2 nao divide com ninguem; na 3 divide so com a cor da tela (que volta da copia sem perda), nunca com a
    // profundidade (volta sem o stencil). No Xenia, com o lugar tirado do espaco livre, a profundidade criada depois
    // caiu por cima das imagens e saia da EDRAM ~120 vezes por segundo
    lcd_edram_base = 0;
    img.edram_base = lcd_edram_base, img.edram_tiles = tiles;
    D3DSURFACE_PARAMETERS sp;
    memset(&sp, 0, sizeof(sp));
    sp.Base = img.edram_base;
    sp.HierarchicalZBase = 0xFFFFFFFF;
    hr = dev->CreateRenderTarget(W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &img.target, &sp);
    if (SUCCEEDED(hr)) hr = dev->CreateTexture(W, H, 1, 0, D3DFMT_A8R8G8B8, 0, &img.tex, NULL);
#else
    hr = dev->CreateTexture(W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &img.tex, NULL);
    if (SUCCEEDED(hr)) hr = img.tex->GetSurfaceLevel(0, &img.target);
    if (SUCCEEDED(hr)) hr = dev->CreateOffscreenPlainSurface(W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &img.readback, NULL);
#endif
    if (FAILED(hr)) fatal("gpu: imagem de tela %ux%u nao foi criada (%08X)", W, H, (unsigned)hr);
#if defined(_XBOX)
    LOG("gpu: imagem de tela %u (%ux%u, escala %u: %ux%u) direto da GPU, EDRAM %u+%u", id, w, h, k, W, H, img.edram_base,
        img.edram_tiles);
#else
    LOG("gpu: imagem de tela %u (%ux%u, escala %u: %ux%u) direto da GPU", id, w, h, k, W, H);
#endif
    return &img;
}

void run_lcd_copy(const Job &j) {
    Surface *s = find_surface(j.addr, j.width, j.height, j.format, false, false);
    if (!s) return;
    if (s->in_target) resolve(s);
    LcdImage *img = lcd_image(j.id, s->width, j.rows, s->k);
#if defined(_XBOX)
    edram_claim(img->edram_base, img->edram_tiles, nullptr, nullptr);
#endif
    dev->SetRenderTarget(0, img->target);
    dev->SetDepthStencilSurface(NULL);
    bound_color = img->target, bound_depth = nullptr;
    float v0 = float(j.row0) / float(s->height), v1 = float(j.row0 + j.rows) / float(s->height);
    if (j.flip) std::swap(v0, v1);
    dev->BeginScene();
    draw_copy(s->copy, img->w * img->k, img->h * img->k, v0, v1);
    dev->EndScene();
#if defined(_XBOX)
    dev->Resolve(D3DRESOLVE_RENDERTARGET0, NULL, img->tex, NULL, 0, 0, NULL, 0, 0, NULL);
#endif
}

// a imagem de tela em ARGB, girada como a tela mostra (capturas do PC)
void run_lcd_read(const Job &j) {
    std::map<uint32_t, LcdImage>::iterator it = lcd_images.find(j.id);
    if (it == lcd_images.end()) return;
    LcdImage &img = it->second;
    const uint32_t k = img.k, W = img.w * k, H = img.h * k;
    std::vector<uint32_t> argb(size_t(W) * H);
#if defined(_XBOX)
    D3DLOCKED_RECT lr;
    if (FAILED(img.tex->LockRect(0, &lr, NULL, D3DLOCK_READONLY))) return;
    XGUntileTextureLevel(W, H, 0, XGGetGpuFormat(D3DFMT_A8R8G8B8), 0, &argb[0], W * 4, NULL, lr.pBits, NULL);
    img.tex->UnlockRect(0);
#else
    if (FAILED(dev->GetRenderTargetData(img.target, img.readback))) return;
    D3DLOCKED_RECT lr;
    if (FAILED(img.readback->LockRect(&lr, NULL, D3DLOCK_READONLY))) return;
    for (uint32_t y = 0; y < H; y++) memcpy(&argb[size_t(y) * W], (uint8_t *)lr.pBits + y * lr.Pitch, W * 4);
    img.readback->UnlockRect();
#endif
    // tela: coluna x = linha row0 + x da imagem; linha y = pixel 239 - y dessa linha. Na escala k: o pixel do centro
    // de cada bloco k x k (as capturas continuam no tamanho do 3DS)
    for (uint32_t y = 0; y < 240; y++)
        for (uint32_t x = 0; x < j.width; x++) {
            uint32_t r = j.row0 + x, c = 239 - y;
            j.out[size_t(y) * j.width + x] =
                r < img.h && c < img.w ? (argb[size_t(r * k + k / 2) * W + c * k + k / 2] | 0xFF000000u) : 0xFF000000u;
        }
}

// ---- texturas ----

struct CachedTexture {
    IDirect3DTexture9 *tex;
    uint64_t hash;
    uint32_t batch;
    uint32_t uploads;
    // Teste 12: textura que mudou de novo depois do primeiro envio guarda os bytes crus do ultimo envio; dai em
    // diante so os ladrilhos 8x8 diferentes sao decodificados (na fase 1-1 um atlas de 1024x1024 mudava um pedaco a
    // cada quadro e era decodificado inteiro ~40 vezes por segundo)
    std::vector<uint8_t> raw;
    uint32_t vram_seen, skips;  // Teste 13: carimbo da VRAM da ultima conferencia; conferencias puladas
    CachedTexture() : tex(nullptr), hash(0), batch(0), uploads(0), vram_seen(0), skips(0) {}
};
std::map<uint64_t, CachedTexture> textures;
uint32_t texture_uploads = 0;
// Teste 12: medidas do custo das texturas na thread do D3D (conferencia por hash x envio)
struct TexStats {
    uint64_t hashed_bytes, uploaded_bytes, hash_ns, upload_ns, lock_ns, diffed_bytes;
    uint32_t checks;
};
TexStats tex_stats = {0, 0, 0, 0, 0, 0, 0};
std::map<uint64_t, uint32_t> tex_upload_count;  // chave -> envios desde o ultimo relatorio

uint64_t texture_key(const TexBind &t) {
    return (uint64_t(t.addr) << 32) ^ (uint64_t(t.width) << 20) ^ (uint64_t(t.height) << 8) ^ t.format;
}

IDirect3DBaseTexture9 *texture_for(const TexBind &b) {
    // render-to-texture: a imagem pode estar so na GPU
    for (size_t i = 0; i < surfaces.size(); i++) {
        Surface *s = surfaces[i];
        if (!s->depth && s->gpu_newer && b.addr < s->addr + s->bytes() && s->addr < b.addr + 1) write_back(s);
    }
    Texture t;
    t.addr = b.addr, t.width = b.width, t.height = b.height, t.format = b.format;
    static const uint32_t BITS[16] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8, 0, 0};
    t.bytes = t.width * t.height * BITS[t.format & 15] / 8;
    uint64_t key = texture_key(b);
    CachedTexture &c = textures[key];
    if (c.tex && c.batch == batch_serial) return c.tex;  // uma conferencia por lote
    t.data = phys(t.addr, t.bytes);
    if (!t.data) return nullptr;
    c.batch = batch_serial;
    uint32_t tile_bytes = 64 * BITS[t.format & 15] / 8;
    // Teste 13: textura da VRAM so e conferida quando alguma escrita do host carimbou suas paginas (DMA, copia,
    // preenchimento, devolucao da GPU); 1 vez em 32 confere tudo mesmo assim. Com os bytes crus guardados, compara so
    // os ladrilhos da faixa carimbada, sem hash
    uint32_t now = 0, lo = 0, hi = t.bytes;
    bool vram = c.tex && vram_changes(t.addr, t.bytes, c.vram_seen, &now, &lo, &hi);
    bool verify = false;
    if (vram) {
        if (lo == hi) {
            verify = g_tex_check || (++c.skips & 31) == 0;
            if (!verify) {
                vram_stats.tex_skips++;
                return c.tex;
            }
            lo = 0, hi = t.bytes;
        }
        c.vram_seen = now;
        vram_stats.tex_checks++;
    } else if (!c.tex) {
        vram_changes(t.addr, t.bytes, 0, &c.vram_seen, &lo, &hi);  // carimbo de partida (antes de ler a memoria)
        lo = 0, hi = t.bytes;
    }
    bool partial = tile_bytes && c.raw.size() == t.bytes;
    static std::vector<uint32_t> changed;
    changed.clear();
    uint64_t h = c.hash;
    if (partial && vram) {
        // compara so a faixa carimbada, ladrilho a ladrilho, com os bytes do ultimo envio
        uint64_t th = os::now_ns();
        uint32_t k0 = lo / tile_bytes, k1 = (hi + tile_bytes - 1) / tile_bytes;
        const uint8_t *old = &c.raw[0];
        for (uint32_t k = k0; k < k1; k++)
            if (memcmp(old + size_t(k) * tile_bytes, t.data + size_t(k) * tile_bytes, tile_bytes) != 0) changed.push_back(k);
        tex_stats.hash_ns += os::now_ns() - th, tex_stats.diffed_bytes += size_t(k1 - k0) * tile_bytes;
        tex_stats.checks++;
        if (changed.empty()) return c.tex;
        if (verify) vram_unknown_write("textura", t.addr, t.width, t.height);
    } else {
        uint64_t th = os::now_ns();
        h = hash_bytes(t.data, t.bytes);
        tex_stats.hash_ns += os::now_ns() - th, tex_stats.hashed_bytes += t.bytes, tex_stats.checks++;
        if (c.tex && c.hash == h) return c.tex;
        if (verify) vram_unknown_write("textura", t.addr, t.width, t.height);
    }
    uint64_t tu = os::now_ns();
    if (!c.tex) {
#if defined(_XBOX)
        HRESULT hr = dev->CreateTexture(t.width, t.height, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &c.tex, NULL);
#else
        HRESULT hr = dev->CreateTexture(t.width, t.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &c.tex, NULL);
#endif
        if (FAILED(hr)) {
            LOG("gpu: textura %ux%u nao foi criada (%08X)", t.width, t.height, (unsigned)hr);
            c.tex = nullptr;
            return nullptr;
        }
    }
    uint32_t sent = t.bytes;
    if (partial && !vram) {  // fora da VRAM: os ladrilhos diferentes, na textura inteira
        uint32_t n = t.bytes / tile_bytes;
        const uint8_t *old = &c.raw[0];
        for (uint32_t k = 0; k < n; k++)
            if (memcmp(old + size_t(k) * tile_bytes, t.data + size_t(k) * tile_bytes, tile_bytes) != 0) changed.push_back(k);
        if (changed.empty()) {
            c.hash = h;
            return c.tex;
        }
    }
    D3DLOCKED_RECT lr;
    uint64_t tl = os::now_ns();
#if defined(_XBOX)
    // Teste 13: na atualizacao parcial nao espera a GPU largar a textura (o LockRect do Xbox bloqueia ate o fim do
    // uso pela GPU): no pior caso um ladrilho do quadro anterior aparece com o desenho novo um quadro antes
    DWORD lock_flags = partial ? D3DLOCK_NOOVERWRITE : 0;
#else
    DWORD lock_flags = 0;
#endif
    HRESULT lock_hr = c.tex->LockRect(0, &lr, NULL, lock_flags);
    tex_stats.lock_ns += os::now_ns() - tl;
    if (SUCCEEDED(lock_hr)) {
        uint32_t *out = (uint32_t *)lr.pBits, pitch = uint32_t(lr.Pitch / 4);
        if (partial) {
            uint32_t tiles_x = t.width / 8;
            uint8_t *old = &c.raw[0];
            sent = 0;
            for (size_t i = 0; i < changed.size(); i++) {
                uint32_t k = changed[i];
                size_t at = size_t(k) * tile_bytes;
                decode_texture_tile_argb(t, k % tiles_x, k / tiles_x, out, pitch);
                memcpy(old + at, t.data + at, tile_bytes);
                sent += tile_bytes;
            }
#if !defined(_XBOX)
            // NSMB2_TEX_CHECK (PC): confere a atualizacao parcial contra a decodificacao inteira
            if (g_tex_check) {
                static std::vector<uint32_t> full;
                full.assign(size_t(t.width) * t.height, 0);
                decode_texture_argb(t, &full[0], t.width);
                uint32_t bad = 0;
                for (uint32_t y = 0; y < t.height; y++)
                    bad += memcmp(&full[size_t(y) * t.width], out + size_t(y) * pitch, t.width * 4) != 0;
                static uint32_t checks = 0;
                if (bad || (++checks % 100) == 1)
                    LOG("gpu: conferencia da textura parcial %08x %ux%u: %u linhas diferentes (%u conferencias)", t.addr,
                        t.width, t.height, bad, checks);
            }
#endif
        } else {
            decode_texture_argb(t, out, pitch);
        }
        c.tex->UnlockRect(0);
    } else {
        partial = false;
        c.raw.clear();  // o conteudo da textura ficou incerto: proximo envio inteiro
    }
    c.uploads++;
    if (!partial && c.uploads >= 2 && tile_bytes) c.raw.assign(t.data, t.data + t.bytes);
    c.hash = h;
    texture_uploads++;
    tex_stats.upload_ns += os::now_ns() - tu, tex_stats.uploaded_bytes += sent;
    tex_upload_count[key]++;
    return c.tex;
}

// ---- estados ----

D3DBLEND blend_factor(uint32_t f) {
    static const D3DBLEND MAP[16] = {D3DBLEND_ZERO, D3DBLEND_ONE, D3DBLEND_SRCCOLOR, D3DBLEND_INVSRCCOLOR,
                                     D3DBLEND_DESTCOLOR, D3DBLEND_INVDESTCOLOR, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA,
                                     D3DBLEND_DESTALPHA, D3DBLEND_INVDESTALPHA, D3DBLEND_BLENDFACTOR,
                                     D3DBLEND_INVBLENDFACTOR, D3DBLEND_BLENDFACTOR, D3DBLEND_INVBLENDFACTOR,
                                     D3DBLEND_SRCALPHASAT, D3DBLEND_ONE};
    return MAP[f & 15];
}
D3DBLENDOP blend_op(uint32_t e) {
    switch (e & 7) {
    case 1: return D3DBLENDOP_SUBTRACT;
    case 2: return D3DBLENDOP_REVSUBTRACT;
    case 3: return D3DBLENDOP_MIN;
    case 4: return D3DBLENDOP_MAX;
    default: return D3DBLENDOP_ADD;
    }
}
D3DCMPFUNC cmp(uint32_t f) {
    static const D3DCMPFUNC MAP[8] = {D3DCMP_NEVER, D3DCMP_ALWAYS, D3DCMP_EQUAL, D3DCMP_NOTEQUAL,
                                      D3DCMP_LESS, D3DCMP_LESSEQUAL, D3DCMP_GREATER, D3DCMP_GREATEREQUAL};
    return MAP[f & 7];
}
D3DSTENCILOP stencil_op(uint32_t o) {
    static const D3DSTENCILOP MAP[8] = {D3DSTENCILOP_KEEP, D3DSTENCILOP_ZERO, D3DSTENCILOP_REPLACE, D3DSTENCILOP_INCRSAT,
                                        D3DSTENCILOP_DECRSAT, D3DSTENCILOP_INVERT, D3DSTENCILOP_INCR, D3DSTENCILOP_DECR};
    return MAP[o & 7];
}
D3DTEXTUREADDRESS address(uint32_t w) {
    switch (w & 7) {
    case 2:
    case 6:
    case 7: return D3DTADDRESS_WRAP;
    case 3: return D3DTADDRESS_MIRROR;
    default: return D3DTADDRESS_CLAMP;  // a cor de borda (modo 1) e tratada no shader
    }
}

void upload_luts(uint64_t key, const float *data) {
    lut_clock++;
    int pick = 0;
    for (int i = 0; i < LUT_CACHE; i++) {
        if (lut_cache[i].tex && lut_cache[i].key == key) {
            lut_cache[i].used = lut_clock;
            lut_tex = lut_cache[i].tex;
            return;
        }
        if (!lut_cache[i].tex ? lut_cache[pick].tex != nullptr : (lut_cache[pick].tex && lut_cache[i].used < lut_cache[pick].used))
            pick = i;
    }
    lut_tex = lut_cache[pick].tex;
    lut_cache[pick].key = key, lut_cache[pick].used = lut_clock;
    lut_sends++;
    if (!lut_tex) {
#if defined(_XBOX)
        HRESULT hr = dev->CreateTexture(256, LUT_ROWS, 1, 0, D3DFMT_LIN_G32R32F, 0, &lut_tex, NULL);
#else
        HRESULT hr = dev->CreateTexture(256, LUT_ROWS, 1, 0, D3DFMT_G32R32F, D3DPOOL_MANAGED, &lut_tex, NULL);
#endif
        if (FAILED(hr)) fatal("gpu: textura das LUTs nao foi criada (%08X)", (unsigned)hr);
        lut_cache[pick].tex = lut_tex;
    }
    D3DLOCKED_RECT lr;
    if (FAILED(lut_tex->LockRect(0, &lr, NULL, 0))) {
        lut_cache[pick].key = 0, lut_cache[pick].used = 0;
        return;
    }
    for (int r = 0; r < LUT_ROWS; r++) memcpy((uint8_t *)lr.pBits + r * lr.Pitch, data + size_t(r) * 512, 512 * 4);
    lut_tex->UnlockRect(0);
}

// declaracao de `n` float4 em TEXCOORD0..n-1 (vertices crus da Etapa 5)
IDirect3DVertexDeclaration9 *raw_decl(uint32_t n) {
    if (!n || n > 16) return nullptr;
    if (!decl_raw[n]) {
        D3DVERTEXELEMENT9 e[17];
        for (uint32_t i = 0; i < n; i++) {
            e[i].Stream = 0, e[i].Offset = WORD(16 * i), e[i].Type = D3DDECLTYPE_FLOAT4;
            e[i].Method = D3DDECLMETHOD_DEFAULT, e[i].Usage = D3DDECLUSAGE_TEXCOORD, e[i].UsageIndex = BYTE(i);
        }
        D3DVERTEXELEMENT9 end = D3DDECL_END();
        e[n] = end;
        if (FAILED(dev->CreateVertexDeclaration(e, &decl_raw[n]))) {
            LOG("gpu: declaracao de %u entradas recusada", n);
            decl_raw[n] = nullptr;
        }
    }
    return decl_raw[n];
}

IDirect3DVertexShader9 *vs_program(uint32_t id) {
    if (!id || id > vs_program_count) return nullptr;
    VsProgram *p = vs_programs[id - 1];
    if (!p->vs && !p->code.empty()) {
        if (FAILED(dev->CreateVertexShader((const DWORD *)&p->code[0], &p->vs))) {
            LOG("gpu: vertex shader %u recusado pelo dispositivo", id);
            p->vs = nullptr;
        }
        p->code.clear();  // criado (ou recusado): o codigo nao e mais preciso
    }
    return p->vs;
}

void run_draw(const Batch &b, const DrawRec &d) {
    Surface *cs = d.color_on ? find_surface(d.color_addr, d.width, d.height, d.color_format, false, true) : nullptr;
    Surface *ds = d.depth_on ? find_surface(d.depth_addr, d.width, d.height, d.depth_format, true, true) : nullptr;
    if (!cs) {
        static int warned = 0;
        if (warned++ < 4) LOG("gpu: desenho so de profundidade ainda nao suportado; ignorado");
        return;
    }
    // texturas antes do alvo: uma textura que e outra superficie pode precisar de devolucao
    uint64_t t0 = os::now_ns();
    IDirect3DBaseTexture9 *tex[3] = {nullptr, nullptr, nullptr};
    for (int u = 0; u < 3; u++)
        if (d.key.sample[u]) tex[u] = texture_for(d.tex[u]);
    uint64_t t1 = os::now_ns();
    part_textures += int64_t(t1 - t0);
    prepare(cs, ds);
    bind(cs, ds);
    if (ds) prepare(ds, cs);
    uint64_t t2 = os::now_ns();
    part_prepare += int64_t(t2 - t1);
    cs->gpu_newer = true;
    if (ds && (d.depth_write || d.stencil)) ds->copy_stale = true;
    cs->copy_stale = true;

    const uint32_t ks = cs->k;  // Teste 17: o alvo e ks vezes maior que o do 3DS
    D3DVIEWPORT9 vp = {0, 0, d.width * ks, d.height * ks, 0.0f, 1.0f};
    dev->SetViewport(&vp);
    // Etapa 5: a GPU recorta e descarta. Modo 1 do PICA (descarta area >= 0 com y para cima) = D3DCULL_CCW aqui
    // (conferido contra o caminho da CPU nas capturas do PC: o mapeamento ao contrario apagava fundos e moedas)
    D3DCULL cull = D3DCULL_NONE;
    if (d.vs && d.cull == 1) cull = D3DCULL_CCW;
    if (d.vs && d.cull == 2) cull = D3DCULL_CW;
#if !defined(_XBOX)
    static const int vs_test = getenv("NSMB2_VS_TEST") ? atoi(getenv("NSMB2_VS_TEST")) : 0;
    if (vs_test & 1) cull = D3DCULL_NONE;
    if ((vs_test & 2) && cull != D3DCULL_NONE) cull = cull == D3DCULL_CW ? D3DCULL_CCW : D3DCULL_CW;
#endif
    dev->SetRenderState(D3DRS_CULLMODE, cull);
    bool z = ds && (d.depth_test || d.depth_write);
    dev->SetRenderState(D3DRS_ZENABLE, z ? D3DZB_TRUE : D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZFUNC, d.depth_test ? cmp(d.depth_func) : D3DCMP_ALWAYS);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, ds && d.depth_write);
    dev->SetRenderState(D3DRS_STENCILENABLE, ds && d.stencil);
    if (ds && d.stencil) {
        dev->SetRenderState(D3DRS_STENCILFUNC, cmp(d.stencil_func));
        dev->SetRenderState(D3DRS_STENCILREF, d.stencil_ref);
        dev->SetRenderState(D3DRS_STENCILMASK, d.stencil_mask);
        dev->SetRenderState(D3DRS_STENCILWRITEMASK, d.stencil_write);
        dev->SetRenderState(D3DRS_STENCILFAIL, stencil_op(d.stencil_ops));
        dev->SetRenderState(D3DRS_STENCILZFAIL, stencil_op(d.stencil_ops >> 4));
        dev->SetRenderState(D3DRS_STENCILPASS, stencil_op(d.stencil_ops >> 8));
    }
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, d.blend);
    if (d.blend) {
        uint32_t c = d.blend_cfg;
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_BLENDOP, blend_op(c));
        dev->SetRenderState(D3DRS_BLENDOPALPHA, blend_op(c >> 8));
        dev->SetRenderState(D3DRS_SRCBLEND, blend_factor(c >> 16));
        dev->SetRenderState(D3DRS_DESTBLEND, blend_factor(c >> 20));
        dev->SetRenderState(D3DRS_SRCBLENDALPHA, blend_factor(c >> 24));
        dev->SetRenderState(D3DRS_DESTBLENDALPHA, blend_factor(c >> 28));
        uint32_t k = d.blend_color;  // PICA: R no byte baixo
        dev->SetRenderState(D3DRS_BLENDFACTOR, D3DCOLOR_ARGB(k >> 24, k & 0xFF, (k >> 8) & 0xFF, (k >> 16) & 0xFF));
    } else if (d.logic != 3) {
        static int warned = 0;
        if (warned++ < 4) LOG("gpu: operacao logica %u ainda nao suportada; desenhando como copia", d.logic);
    }
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, d.write_mask);
    {
        // tesoura do jogo e, com o vertex shader na GPU, o viewport (o D3D recorta na borda da superficie; o PICA
        // recorta no viewport). Coordenadas do PICA (y para cima), fim exclusivo
        int x0 = 0, y0 = 0, x1 = int(d.width), y1 = int(d.height);
        bool on = false;
#if !defined(_XBOX)
        if (d.vs && !(vs_test & 4)) {
#else
        if (d.vs) {
#endif
            int vx0 = int(ceilf(d.vp[0] - 0.5f)), vy0 = int(ceilf(d.vp[1] - 0.5f));
            int vx1 = int(ceilf(d.vp[2] - 0.5f)), vy1 = int(ceilf(d.vp[3] - 0.5f));
            if (vx0 > x0 || vy0 > y0 || vx1 < x1 || vy1 < y1) {
                on = true;
                x0 = std::max(x0, vx0), y0 = std::max(y0, vy0), x1 = std::min(x1, vx1), y1 = std::min(y1, vy1);
            }
        }
        if (d.scissor == 3) {
            on = true;
            x0 = std::max(x0, d.sx0), y0 = std::max(y0, d.sy0);
            x1 = std::min(x1, d.sx1 + 1), y1 = std::min(y1, d.sy1 + 1);
        }
        if (on) {
            if (x1 <= x0 || y1 <= y0) return;  // nada visivel
            RECT r;
            r.left = x0 * int(ks), r.right = x1 * int(ks);
            r.top = (int(d.height) - y1) * int(ks), r.bottom = (int(d.height) - y0) * int(ks);
            dev->SetScissorRect(&r);
        }
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, on ? TRUE : FALSE);
    }
    for (int u = 0; u < 3; u++) {
        if (!d.key.sample[u]) continue;
        dev->SetTexture(u, tex[u]);
        dev->SetSamplerState(u, D3DSAMP_MAGFILTER, d.tex[u].mag_linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(u, D3DSAMP_MINFILTER, d.tex[u].min_linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        dev->SetSamplerState(u, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(u, D3DSAMP_ADDRESSU, address(d.tex[u].wrap_s));
        dev->SetSamplerState(u, D3DSAMP_ADDRESSV, address(d.tex[u].wrap_t));
    }
    if (d.lut >= 0) {
        if (lut_batch != &b || lut_uploaded != d.lut) {
            uint32_t ref = b.lut_refs[size_t(d.lut)];
            upload_luts(b.lut_keys[size_t(d.lut)],
                        ref >> 31 ? g_lut_store[ref & 0x7FFFFFFF] : &b.luts[size_t(ref) * LUT_FLOATS]);
            lut_batch = &b, lut_uploaded = d.lut;
        }
        dev->SetTexture(3, lut_tex);
        dev->SetSamplerState(3, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(3, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(3, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(3, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }
    IDirect3DPixelShader9 *ps = pixel_shader_for(d.key);
    if (!ps) return;
    dev->SetPixelShader(ps);
    dev->SetPixelShaderConstantF(0, &d.consts[0][0], PC_COUNT);
    HRESULT hr;
    if (d.vs) {
        IDirect3DVertexShader9 *v = vs_program(d.vs);
        IDirect3DVertexDeclaration9 *decl = raw_decl(d.inputs);
        if (!v || !decl) return;
        dev->SetVertexDeclaration(decl);
        dev->SetVertexShader(v);
        if (uni_batch != &b || uni_uploaded != d.uni) {
            dev->SetVertexShaderConstantF(0, &b.uniforms[size_t(d.uni) * 384], 96);
            uni_batch = &b, uni_uploaded = d.uni;
        }
        // o meio pixel do D3D9 em vsk[1] e vsk[3] foi gravado para o tamanho do 3DS: troca pelo do alvo na escala
        float W = float(d.width), H = float(d.height);
        float kx = d.vsk[1] + 1.0f / W - 1.0f / (W * float(ks)), ky = d.vsk[3] - 1.0f / H + 1.0f / (H * float(ks));
        float k[12] = {1, 1, 1, 1, d.vsk[0], kx, d.vsk[2], ky, d.vsk[4], d.vsk[5], 0, 0};
        dev->SetVertexShaderConstantF(96, k, 3);
        dev->SetVertexShaderConstantF(99, &d.fixedv[0][0], 16);
        hr = dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, d.count, d.icount / 3, &b.indices[d.ifirst], D3DFMT_INDEX16,
                                         b.raw.p + d.raw_first, d.inputs * 16);
    } else {
        dev->SetVertexDeclaration(decl_draw);
        dev->SetVertexShader(vs_draw);
        float half[4] = {-1.0f / float(d.width * ks), 1.0f / float(d.height * ks), 0, 0};
        dev->SetVertexShaderConstantF(100, half, 1);
        hr = dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, d.count, d.icount / 3, &b.indices[d.ifirst], D3DFMT_INDEX16,
                                         &b.verts[d.first], sizeof(GpuVertex));
    }
    static int failures = 0;
    if (FAILED(hr) && failures++ < 8) LOG("gpu: DrawPrimitiveUP falhou (%08X)", (unsigned)hr);
    part_draw += int64_t(os::now_ns() - t2);
}

void run_batch(const Batch &b) {
    batch_serial++;
    lut_uploaded = -2;  // os lotes sao reaproveitados: o indice da LUT vale so dentro deste
    uni_uploaded = -2;
    dev->BeginScene();  // o D3D9 do PC recusa desenhos fora de uma cena (D3DERR_INVALIDCALL)
    for (size_t i = 0; i < b.draws.size(); i++) run_draw(b, b.draws[i]);
    dev->EndScene();
}

void run_readback(uint32_t addr, uint32_t size) {
    static int calls = 0;
    if (calls++ < 6) {
        LOG("gpu: pedido de leitura %08x +%#x (%u superficies)", addr, size, unsigned(surfaces.size()));
        for (size_t i = 0; i < surfaces.size(); i++)
            LOG("gpu:   superficie %08x %ux%u bytes %#x gpu_newer %d", surfaces[i]->addr, surfaces[i]->width,
                surfaces[i]->height, surfaces[i]->bytes(), surfaces[i]->gpu_newer);
    }
    for (size_t i = 0; i < surfaces.size(); i++) {
        Surface *s = surfaces[i];
        if (!s->depth && s->gpu_newer && addr < s->addr + s->bytes() && s->addr < addr + size) write_back(s);
    }
}

void run_fill(uint32_t start, uint32_t end, uint32_t value, uint32_t control) {
    (void)value, (void)control;
    for (size_t i = 0; i < surfaces.size(); i++) {
        Surface *s = surfaces[i];
        if (s->addr != start || s->addr + s->bytes() != end) continue;
        // a memoria ja foi preenchida pela CPU: limpa o alvo com a cor do primeiro pixel e marca em acordo
        const uint8_t *g = phys(s->addr, s->bytes());
        if (!g) continue;
        claim(s, nullptr);
        bind(s->depth ? nullptr : s, s->depth ? s : nullptr);
        if (s->depth) {
            // so com um render target ligado o Clear funciona: usa um alvo de cor qualquer do mesmo tamanho
            Surface *any = nullptr;
            for (size_t j = 0; j < surfaces.size() && !any; j++)
                if (!surfaces[j]->depth && surfaces[j]->width == s->width && surfaces[j]->height == s->height) any = surfaces[j];
            if (!any) continue;
            bind(any, s);
            D3DVIEWPORT9 vp = {0, 0, s->sw(), s->sh(), 0.0f, 1.0f};  // o Clear vale para o viewport
            dev->SetViewport(&vp);
            uint32_t z = s->format == 0 ? load16(g) : uint32_t(g[0] | (g[1] << 8) | (g[2] << 16));
            float zf = float(z) / float(s->format == 0 ? 0xFFFF : 0xFFFFFF);
            DWORD stencil = s->format == 3 ? g[3] : 0;
            dev->Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, zf, stencil);
            s->in_target = true;
        } else {
            Rgba c = fb_decode(s->format, g);
            D3DVIEWPORT9 vp = {0, 0, s->sw(), s->sh(), 0.0f, 1.0f};
            dev->SetViewport(&vp);
            dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_ARGB(c.a, c.r, c.g, c.b), 1.0f, 0);
            s->in_target = true;
            s->copy_stale = true;
            s->gpu_newer = false;
            s->sync_hash = guest_hash(*s);
        }
    }
}

// ======================================================================= lado do jogo: gravacao

uint32_t sext10(uint32_t v) { return uint32_t(int32_t(v << 22) >> 22); }

void set_const(DrawRec &d, int reg, float x, float y, float z, float w) {
    d.consts[reg][0] = x, d.consts[reg][1] = y, d.consts[reg][2] = z, d.consts[reg][3] = w;
}
void set_color255(DrawRec &d, int reg, uint32_t c) {
    set_const(d, reg, float(c & 0xFF), float((c >> 8) & 0xFF), float((c >> 16) & 0xFF), float(c >> 24));
}

float f16(uint32_t v) {
    if ((v & 0x7FFF) == 0) return 0.0f;
    return bits_float(((v & 0x8000) << 16) | ((((v >> 10) & 0x1F) + 127 - 15) << 23) | ((v & 0x3FF) << 13));
}
float f20(uint32_t v) {
    if ((v & 0x7FFFF) == 0) return 0.0f;
    return bits_float(((v & 0x80000) << 12) | ((((v >> 12) & 0x7F) + 127 - 63) << 23) | ((v & 0xFFF) << 11));
}
void light_color(DrawRec &d, int reg, uint32_t c) {
    set_const(d, reg, float((c >> 20) & 0x3FF) / 255.0f, float((c >> 10) & 0x3FF) / 255.0f, float(c & 0x3FF) / 255.0f, 0);
}
float s13(uint32_t v) { return float(int32_t(v << 19) >> 19) / 2047.0f; }

bool lut_supported(uint32_t config, int sampler) {
    switch (sampler) {
    case 0: return config != 1;                                   // D0
    case 1: return config != 0 && config != 1 && config != 5;     // D1
    case 8: return config != 2 && config != 3;                    // SPOT
    case 3: return config != 0 && config != 2 && config != 4;     // FR
    case 6: return config != 3;                                   // RR
    default: return config == 4 || config == 5 || config == 8;    // RG, RB
    }
}

void latch_lighting(DrawRec &d) {
    ShaderKey &k = d.key;
    k.lighting = 1;
    uint32_t c0 = regs[LIGHTING_CONFIG0], c1 = regs[LIGHTING_CONFIG1];
    k.light_count = uint8_t((regs[LIGHTING_NUM_LIGHTS] & 7) + 1);
    k.light_config = uint8_t((c0 >> 4) & 0xF);
    k.shadow = c0 & 1, k.primary_alpha = (c0 >> 2) & 1, k.secondary_alpha = (c0 >> 3) & 1;
    k.shadow_primary = (c0 >> 16) & 1, k.shadow_secondary = (c0 >> 17) & 1, k.shadow_invert = (c0 >> 18) & 1;
    k.shadow_alpha = (c0 >> 19) & 1, k.bump_selector = (c0 >> 22) & 3, k.shadow_selector = (c0 >> 24) & 3;
    k.clamp_highlights = (c0 >> 27) & 1, k.bump_mode = (c0 >> 28) & 3, k.bump_renorm = !((c0 >> 30) & 1);
    uint32_t abs = regs[LIGHTING_LUT_ABS], input = regs[LIGHTING_LUT_INPUT], scale = regs[LIGHTING_LUT_SCALE];
    static const float SCALES[8] = {1, 2, 4, 8, 0, 0, 0.25f, 0.5f};
    static const int SHIFT[7] = {0, 4, 8, 12, 24, 20, 16};      // d0 d1 sp fr rr rg rb
    static const int DISABLE[7] = {16, 17, -1, 19, 20, 21, 22};
    static const int SAMPLER[7] = {0, 1, 8, 3, 6, 5, 4};
    for (int u = 0; u < 7; u++) {
        int sh = SHIFT[u];
        k.lut[u].enabled = (DISABLE[u] < 0 || !((c1 >> DISABLE[u]) & 1)) && lut_supported(k.light_config, SAMPLER[u]);
        k.lut[u].abs = !((abs >> (sh + 1)) & 1);
        k.lut[u].input = uint8_t((input >> sh) & 7);
        set_const(d, PC_LUT_SCALE + u, SCALES[(scale >> sh) & 7], 0, 0, 0);
    }
    uint32_t amb = regs[LIGHTING_AMBIENT];
    light_color(d, PC_AMBIENT, amb);
    uint32_t perm = regs[LIGHTING_PERMUTATION];
    for (int i = 0; i < k.light_count; i++) {
        int num = int((perm >> (4 * i)) & 7);
        const uint32_t *r = &regs[LIGHT0 + 0x10 * num];
        ShaderKey::Light &L = k.light[i];
        L.num = uint8_t(num);
        L.directional = r[9] & 1, L.two_sided = (r[9] >> 1) & 1, L.geo0 = (r[9] >> 2) & 1, L.geo1 = (r[9] >> 3) & 1;
        L.dist = !((c1 >> (24 + num)) & 1);
        L.spot = !((c1 >> (8 + num)) & 1) && k.lut[2].enabled;
        L.shadowed = !((c1 >> num) & 1);
        int c = PC_LIGHTS + 7 * i;
        light_color(d, c + 0, r[0]);
        light_color(d, c + 1, r[1]);
        light_color(d, c + 2, r[2]);
        light_color(d, c + 3, r[3]);
        set_const(d, c + 4, f16(r[4] & 0xFFFF), f16(r[4] >> 16), f16(r[5] & 0xFFFF), 0);
        set_const(d, c + 5, s13(r[6] & 0x1FFF), s13((r[6] >> 16) & 0x1FFF), s13(r[7] & 0x1FFF), 0);
        set_const(d, c + 6, f20(r[10] & 0xFFFFF), f20(r[11] & 0xFFFFF), 0, 0);
    }
}

// Teste 12: conversao das LUTs por tabela, sem int -> float por entrada (no Xenon cada conversao passa pela memoria,
// ~40 ciclos)
struct LutTables {
    float value[4096], diff[2048];  // float(x) / 4095 e float(x) / 2047, como antes
    LutTables() {
        for (int i = 0; i < 4096; i++) value[i] = float(i) / 4095.0f;
        for (int i = 0; i < 2048; i++) diff[i] = float(i) / 2047.0f;
    }
};
const LutTables g_lut_tables;
uint32_t g_lut_snapshots = 0;  // retratos novos desde o ultimo relatorio

// Teste 13: chave de conteudo das LUTs: hash por tabela, refeito so nas tabelas que mudaram (a escrita do pica so
// marca quando o valor muda). O jogo alterna poucos conjuntos de LUT entre os modelos: o lote guarda um retrato por
// conjunto e o D3D guarda uma textura por conjunto
uint64_t g_lut_table_hash[25];
uint64_t g_lut_key = 0;
uint64_t lut_key() {
    if (lut_dirty_tables) {
        for (int t = 0; t < 25; t++)
            if ((lut_dirty_tables >> t) & 1)
                g_lut_table_hash[t] = t < 24 ? hash_bytes((const uint8_t *)lighting_lut[t], sizeof(lighting_lut[t]))
                                             : hash_bytes((const uint8_t *)fog_lut, sizeof(fog_lut));
        lut_dirty_tables = 0;
        g_lut_key = hash_bytes((const uint8_t *)g_lut_table_hash, sizeof(g_lut_table_hash)) | 1;  // nunca 0
    }
    return g_lut_key;
}

// retrato das LUTs (iluminacao 0-23, neblina 24) no lote, so quando mudaram
int snapshot_luts() {
    if (rec.lut_index >= 0 && rec.lut_version == lighting_lut_version && rec.fog_version == fog_lut_version)
        return rec.lut_index;
    uint64_t key = lut_key();
    rec.lut_version = lighting_lut_version, rec.fog_version = fog_lut_version;
    for (size_t i = 0; i < recording->lut_keys.size(); i++)
        if (recording->lut_keys[i] == key) return rec.lut_index = int(i);
    recording->lut_keys.push_back(key);
    rec.lut_index = int(recording->lut_keys.size() - 1);
    static std::map<uint64_t, uint32_t> stored;
    static uint32_t store_count = 0;
    std::map<uint64_t, uint32_t>::const_iterator it = stored.find(key);
    if (it != stored.end()) {
        recording->lut_refs.push_back(0x80000000u | it->second);
        return rec.lut_index;
    }
    g_lut_snapshots++;
    float *l;
    if (store_count < LUT_STORE) {
        float *mine = new float[LUT_FLOATS];
        memset(mine, 0, LUT_FLOATS * sizeof(float));
        l = mine;
        g_lut_store[store_count] = mine;
        stored[key] = store_count;
        recording->lut_refs.push_back(0x80000000u | store_count++);
    } else {
        size_t at = recording->luts.size();
        recording->luts.resize(at + LUT_FLOATS);
        l = &recording->luts[at];
        recording->lut_refs.push_back(uint32_t(at / LUT_FLOATS));
    }
    for (int t = 0; t < 24; t++)
        for (int i = 0; i < 256; i++) {
            uint32_t e = lighting_lut[t][i];
            float diff = g_lut_tables.diff[(e >> 12) & 0x7FF];
            l[size_t(t * 512 + i * 2)] = g_lut_tables.value[e & 0xFFF];
            l[size_t(t * 512 + i * 2 + 1)] = (e >> 23) & 1 ? -diff : diff;
        }
    for (int i = 0; i < 128; i++) {
        uint32_t e = fog_lut[i];
        l[size_t(24 * 512 + i * 2)] = float((e >> 13) & 0x7FF) / 2047.0f;
        l[size_t(24 * 512 + i * 2 + 1)] = float(int32_t(e << 19) >> 19) / 2047.0f;
    }
    return rec.lut_index;
}

const uint32_t TEV_STAGE[6] = {0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8};
const uint32_t UNIT_BASE[3] = {TEX0_BORDER, 0x091, 0x099};
const uint32_t UNIT_FORMAT[3] = {TEX0_FORMAT, 0x096, 0x09E};

}  // namespace

// ======================================================================= interface

bool init(void *device) {
    dev = (IDirect3DDevice9 *)device;
    queue_lock = new os::Mutex;
    wait_lock = new os::Mutex;
    range_lock = new os::Mutex;
    shader_cache_lock = new os::Mutex;
    job_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    progress_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    done_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    std::vector<uint8_t> code;
    if (!compile(vertex_shader(), "vs_3_0", code)) return false;
    dev->CreateVertexShader((const DWORD *)&code[0], &vs_draw);
    const char *copy_vs = "struct I { float4 p : POSITION; float2 t : TEXCOORD0; };\n"
                          "struct O { float4 p : POSITION; float2 t : TEXCOORD0; };\n"
                          "O main(I i) { O o; o.p = i.p; o.t = i.t; return o; }\n";
    const char *copy_ps = "sampler s0 : register(s0);\nfloat4 main(float2 t : TEXCOORD0) : COLOR0 { return tex2D(s0, t); }\n";
    if (!compile(copy_vs, "vs_3_0", code)) return false;
    dev->CreateVertexShader((const DWORD *)&code[0], &vs_copy);
    if (!compile(copy_ps, "ps_3_0", code)) return false;
    dev->CreatePixelShader((const DWORD *)&code[0], &ps_copy);
#if defined(_XBOX)
    const char *depth_ps = "sampler s0 : register(s0);\n"
                           "float4 main(float2 t : TEXCOORD0, out float d : DEPTH) : COLOR0 { d = tex2D(s0, t).x; return 0; }\n";
    if (compile(depth_ps, "ps_3_0", code)) dev->CreatePixelShader((const DWORD *)&code[0], &ps_depth);
#endif
    D3DVERTEXELEMENT9 draw[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                {0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
                                {0, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
                                {0, 48, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1},
                                {0, 64, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2},
                                {0, 80, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 3},
                                D3DDECL_END()};
    D3DVERTEXELEMENT9 copy[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
                                D3DDECL_END()};
    dev->CreateVertexDeclaration(draw, &decl_draw);
    dev->CreateVertexDeclaration(copy, &decl_copy);
    g_scale = uint32_t(hle::settings().scale);
#if defined(_XBOX)
    // ate a escala 2 tudo cabe depois do back buffer de 1280x720 (720 ladrilhos), como antes; na 3 a cor e a
    // profundidade da tela (780 ladrilhos cada) comecam do inicio, que o frontend so usa depois dos lotes
    edram_next = g_scale >= 3 ? 0 : 720;
#endif
    LOG("gpu: resolucao interna %ux (tela de cima %ux%u)", g_scale, 400 * g_scale, 240 * g_scale);
    rec.lut_index = -1;
    rec.uni_index = -1;
    g_active = true;
    LOG("gpu: caminho de GPU ligado (D3D9)");
    return true;
}

HANDLE work_event() { return job_event; }

bool service() {
    bool any = false;
    // so os trabalhos que ja estavam na fila: com a fila sempre reposta pelo jogo, esvaziar tudo prendia esta thread
    // aqui para sempre e a tela nunca era apresentada (teste 04 no console: tela preta)
    size_t budget;
    {
        os::Lock lk(*queue_lock);
        budget = jobs.size();
    }
    for (; budget; budget--) {
        Job j;
        {
            os::Lock lk(*queue_lock);
            if (jobs.empty()) break;
            j = jobs.front();
            jobs.pop_front();
        }
        any = true;
        uint64_t t0 = os::now_ns();
        switch (j.type) {
        case JOB_BATCH: run_batch(*j.batch); break;
        case JOB_READBACK: run_readback(j.addr, j.size); break;
        case JOB_FILL: run_fill(j.addr, j.addr + j.size, j.value, j.control); break;
        case JOB_LCD_COPY: run_lcd_copy(j); break;
        case JOB_LCD_READ: run_lcd_read(j); break;
        default: break;
        }
#if defined(_XBOX)
        // a copia persistente acompanha a EDRAM (que some no Present)
        if (j.type == JOB_BATCH || j.type == JOB_FILL) {
            uint64_t tr = os::now_ns();
            for (size_t i = 0; i < surfaces.size(); i++) resolve(surfaces[i]);
            part_resolve += int64_t(os::now_ns() - tr);
        }
#endif
        run_ns[j.type] += int64_t(os::now_ns() - t0);
        if (j.type == JOB_BATCH) {
            InterlockedDecrement(&pending_batches);
            SetEvent(progress_event);
            j.batch->draws.clear();
            j.batch->verts.clear();
            j.batch->indices.clear();
            j.batch->luts.clear();
            j.batch->lut_keys.clear();
            j.batch->lut_refs.clear();
            j.batch->raw.n = 0;
            j.batch->uniforms.clear();
            os::Lock lk(*queue_lock);
            free_batches.push_back(j.batch);
        }
        if (j.wait) SetEvent(done_event);
    }
    return any;
}

void report(double seconds) {
    static const char *NAMES[6] = {"", "lotes", "leituras", "limpezas", "telas", "capturas"};
    for (int t = 1; t < 6; t++) {
        if (!job_count[t]) continue;
        LOG("gpu: %s %.0f/s, espera %.1f ms/s, execucao %.1f ms/s", NAMES[t], job_count[t] / seconds,
            wait_ns[t] / 1e6 / seconds, run_ns[t] / 1e6 / seconds);
        wait_ns[t] = run_ns[t] = 0, job_count[t] = 0;
    }
    LOG("gpu: partes dos lotes (ms/s): texturas %.1f, conferencia/recarga dos alvos %.1f, estados+desenho %.1f, resolve %.1f",
        part_textures / 1e6 / seconds, part_prepare / 1e6 / seconds, part_draw / 1e6 / seconds,
        part_resolve / 1e6 / seconds);
    part_textures = part_prepare = part_draw = part_resolve = 0;
    MEMORYSTATUS ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);
    LOG("gpu: %u texturas enviadas, %u retratos de LUT, %u shaders no cache, fila maxima %u, %u superficies; memoria "
        "livre %u MB de %u MB",
        texture_uploads, g_lut_snapshots, unsigned(shaders.size()), queue_peak, unsigned(surfaces.size()),
        unsigned(ms.dwAvailPhys >> 20), unsigned(ms.dwTotalPhys >> 20));
#if defined(_XBOX)
    if (edram_evictions) LOG("gpu: EDRAM: %.0f trocas/s (alvo guardado na copia para outro usar o lugar)",
                             edram_evictions / seconds);
    edram_evictions = 0;
#endif
    texture_uploads = 0;
    g_lut_snapshots = 0;
    {
        os::Lock lk(*shader_cache_lock);
        if (shader_cache.loaded || shader_cache.compiled)
            LOG("gpu: shaders: %u do cache em disco (%.0f ms), %u compilados (%.0f ms), %u gravados", shader_cache.loaded,
                shader_cache.load_ns / 1e6, shader_cache.compiled, shader_cache.compile_ns / 1e6, shader_cache.written);
        ShaderCacheStats z = {0, 0, 0, 0, 0};
        shader_cache = z;
    }
    {
        uint64_t top = 0;
        uint32_t top_n = 0;
        for (std::map<uint64_t, uint32_t>::const_iterator it = tex_upload_count.begin(); it != tex_upload_count.end(); ++it)
            if (it->second > top_n) top = it->first, top_n = it->second;
        LOG("gpu: texturas: %.0f conferencias/s, %.1f MB/s no hash e %.1f MB/s comparados (%.0f ms/s), %.1f MB/s "
            "enviados (%.0f ms/s, travas %.0f ms/s); a mais reenviada %08x %ux%u formato %u: %u vezes",
            tex_stats.checks / seconds, tex_stats.hashed_bytes / 1048576.0 / seconds,
            tex_stats.diffed_bytes / 1048576.0 / seconds, tex_stats.hash_ns / 1e6 / seconds,
            tex_stats.uploaded_bytes / 1048576.0 / seconds, tex_stats.upload_ns / 1e6 / seconds,
            tex_stats.lock_ns / 1e6 / seconds, uint32_t(top >> 32), uint32_t((top >> 20) & 0x7FF),
            uint32_t((top >> 8) & 0x7FF), uint32_t(top & 0xFF), top_n);
        LOG("gpu: VRAM: texturas %.0f/s puladas e %.0f/s conferidas, alvos %.0f/s pulados e %.0f/s conferidos, %u "
            "mudancas sem escrita conhecida; LUTs: %u texturas enviadas",
            vram_stats.tex_skips / seconds, vram_stats.tex_checks / seconds, vram_stats.surf_skips / seconds,
            vram_stats.surf_checks / seconds, vram_stats.unknown, lut_sends);
        VramStats vz = {0, 0, 0, 0, 0};
        vram_stats = vz;
        lut_sends = 0;
        TexStats z = {0, 0, 0, 0, 0, 0, 0};
        tex_stats = z;
        tex_upload_count.clear();
    }
    queue_peak = 0;
}

void presented() {
    bound_color = bound_depth = nullptr;
#if defined(_XBOX)
    // a EDRAM nao sobrevive ao Present (XDK): cor e profundidade voltam das copias persistentes quando usadas
    for (size_t i = 0; i < surfaces.size(); i++) surfaces[i]->in_target = false;
#endif
}

bool active() { return g_active; }

void begin_draw() {
    if (!recording) recording = new_batch();
    DrawRec &d = rec.d;
    memset(&d, 0, sizeof(d));
    rec.skip = true;
    uint32_t dim = regs[FB_DIM];
    d.width = dim & 0x7FF;
    d.height = ((dim >> 12) & 0x3FF) + 1;
    if (!d.width || d.height < 2) return;
    d.color_format = render_target_format(regs[COLOR_FORMAT]);
    d.depth_format = regs[DEPTH_FORMAT] & 3;
    d.color_addr = (regs[COLOR_ADDR] & 0x0FFFFFFF) << 3;  // enderecos fisicos, como os registradores
    d.depth_addr = (regs[DEPTH_ADDR] & 0x0FFFFFFF) << 3;
    d.color_on = regs[COLOR_WRITE_ALLOW] && phys(d.color_addr, 1) != nullptr;
    bool depth_used = regs[DEPTH_STENCIL_READ_ALLOW] || regs[DEPTH_STENCIL_WRITE_ALLOW];
    d.depth_on = depth_used && regs[DEPTH_ADDR] && phys(d.depth_addr, 1) != nullptr;
    if (!d.color_on && !d.depth_on) return;

    // saida
    uint32_t a = regs[ALPHA_TEST];
    d.key.alpha_test = a & 1, d.key.alpha_func = (a >> 4) & 7;
    set_const(d, PC_ALPHA_REF, float((a >> 8) & 0xFF), 0, 0, 0);
    uint32_t dm = regs[DEPTH_COLOR_MASK];
    bool can_write = regs[DEPTH_STENCIL_WRITE_ALLOW] != 0;
    d.depth_test = (dm & 1) != 0, d.depth_func = (dm >> 4) & 7;
    d.depth_write = ((dm >> 12) & 1) && can_write;
    d.write_mask = (dm >> 8) & 0xF;
    uint32_t s = regs[STENCIL_TEST];
    d.stencil = d.depth_format == 3 && (s & 1);
    d.stencil_func = (s >> 4) & 7, d.stencil_ref = uint8_t(s >> 16), d.stencil_mask = uint8_t(s >> 24);
    d.stencil_write = can_write ? uint8_t(s >> 8) : 0;
    d.stencil_ops = regs[STENCIL_OP];
    d.blend = ((regs[COLOR_OP] >> 8) & 1) != 0;
    d.blend_cfg = regs[BLEND_FUNC];
    d.blend_color = regs[BLEND_COLOR];
    d.logic = regs[LOGIC_OP] & 0xF;
    // rasterizador
    rec.cull = regs[CULL_MODE] & 3;
    d.scissor = regs[SCISSOR_MODE] & 3;
    d.sx0 = int(regs[SCISSOR_MIN] & 0x3FF), d.sy0 = int((regs[SCISSOR_MIN] >> 16) & 0x3FF);
    d.sx1 = int(regs[SCISSOR_MAX] & 0x3FF), d.sy1 = int((regs[SCISSOR_MAX] >> 16) & 0x3FF);
    rec.half_w = f24(regs[VIEWPORT_WIDTH]), rec.half_h = f24(regs[VIEWPORT_HEIGHT]);
    rec.vx = float(int32_t(sext10(regs[VIEWPORT_XY] & 0x3FF))), rec.vy = float(int32_t(sext10((regs[VIEWPORT_XY] >> 16) & 0x3FF)));
    rec.depth_scale = f24(regs[DEPTH_SCALE]), rec.depth_offset = f24(regs[DEPTH_OFFSET]);
    d.key.wbuffer = !(regs[DEPTHMAP_ENABLE] & 1);

    // texturas
    bool lighting = !(regs[LIGHTING_OFF] & 1);
    for (int u = 0; u < 3; u++) {
        if (!((regs[TEX_CONFIG] >> u) & 1)) continue;
        const uint32_t *r = &regs[UNIT_BASE[u]];
        uint32_t param = r[2];
        if (u == 0 && ((param >> 28) & 7) != 0 && ((param >> 28) & 7) != 3) continue;  // cubo/sombra: ainda nao
        TexBind &t = d.tex[u];
        t.height = r[1] & 0x7FF, t.width = (r[1] >> 16) & 0x7FF;
        t.format = regs[UNIT_FORMAT[u]] & 0xF;
        t.mag_linear = (param >> 1) & 1, t.min_linear = (param >> 2) & 1;
        t.wrap_t = (param >> 8) & 7, t.wrap_s = (param >> 12) & 7;
        t.addr = (r[4] & 0x0FFFFFFF) << 3;
        if (!t.width || !t.height || ((t.width | t.height) & 7) || t.format > 13) {
            t.width = 0;
            continue;
        }
        d.key.border[u][0] = (t.wrap_s & 3) == 1, d.key.border[u][1] = (t.wrap_t & 3) == 1;
        set_color255(d, PC_BORDER + u, r[0]);
    }
    d.key.tex2_uses_tex1 = (regs[TEX_CONFIG] >> 13) & 1;
    d.key.tex0_projected = ((regs[TEX0_PARAM] >> 28) & 7) == 3;

    // TEV
    uint32_t buffer_config = regs[TEV_BUFFER_CONFIG];
    int count = 6;
    for (int i = 0; i < 6; i++) {
        const uint32_t *r = &regs[TEV_STAGE[i]];
        ShaderKey::Stage &st = d.key.tev[i];
        for (int k2 = 0; k2 < 3; k2++) {
            st.csrc[k2] = uint8_t((r[0] >> (4 * k2)) & 0xF), st.asrc[k2] = uint8_t((r[0] >> (16 + 4 * k2)) & 0xF);
            st.cop[k2] = uint8_t((r[1] >> (4 * k2)) & 0xF), st.aop[k2] = uint8_t((r[1] >> (12 + 4 * k2)) & 7);
        }
        st.ccomb = uint8_t(r[2] & 0xF), st.acomb = uint8_t((r[2] >> 16) & 0xF);
        st.cscale = uint8_t(r[4] & 3), st.ascale = uint8_t((r[4] >> 16) & 3);
        if (st.cscale == 3) st.cscale = 2;
        if (st.ascale == 3) st.ascale = 2;
        st.update_color = i < 4 && ((buffer_config >> (8 + i)) & 1);
        st.update_alpha = i < 4 && ((buffer_config >> (12 + i)) & 1);
        set_color255(d, PC_TEV_CONST + i, r[3]);
    }
    while (count > 0) {
        const ShaderKey::Stage &st = d.key.tev[count - 1];
        bool pass = st.ccomb == 0 && st.acomb == 0 && st.csrc[0] == 0xF && st.asrc[0] == 0xF && st.cop[0] == 0 &&
                    st.aop[0] == 0 && st.cscale == 0 && st.ascale == 0;
        if (!pass) break;
        count--;
    }
    for (int i = count; i < 6; i++) memset(&d.key.tev[i], 0, sizeof(d.key.tev[i]));
    d.key.tev_count = uint8_t(count);
    set_color255(d, PC_BUFFER_INIT, regs[TEV_BUFFER_COLOR]);
    bool used[16];
    memset(used, 0, sizeof(used));
    for (int i = 0; i < count; i++)
        for (int k2 = 0; k2 < 3; k2++) used[d.key.tev[i].csrc[k2]] = used[d.key.tev[i].asrc[k2]] = true;
    uint32_t c0 = regs[LIGHTING_CONFIG0];
    bool lighting_reads_tex = lighting && ((c0 & 1) || ((c0 >> 28) & 3));
    for (int u = 0; u < 3; u++) d.key.sample[u] = (used[3 + u] || lighting_reads_tex) && d.tex[u].width;
    for (int u = 0; u < 3; u++)
        if (!d.key.sample[u]) d.key.border[u][0] = d.key.border[u][1] = 0;
    // so as fontes usadas pesam na chave
    if (lighting && (used[1] || used[2])) latch_lighting(d);
    uint32_t fog = regs[TEV_BUFFER_CONFIG];
    d.key.fog = (fog & 7) == 5, d.key.fog_flip = (fog >> 16) & 1;
    uint32_t fc = regs[FOG_COLOR];
    set_const(d, PC_FOG_COLOR, float(fc & 0xFF), float((fc >> 8) & 0xFF), float((fc >> 16) & 0xFF), 255);
    d.lut = (d.key.lighting || d.key.fog) ? snapshot_luts() : -1;
    d.first = uint32_t(recording->verts.size());
    d.count = 0;
    d.ifirst = uint32_t(recording->indices.size());
    d.icount = 0;
    rec.skip = false;
}

namespace {
// projeta um vertice para o D3D com o estado do desenho atual (seguro entre faixas: so le)
void to_gpu(const Vertex &v, GpuVertex &o, float *sx, float *sy) {
    const DrawRec &d = rec.d;
    const float *a = v.a;
    float w = a[POS + 3], inv_w = 1.0f / w;
    *sx = (a[POS] * inv_w + 1.0f) * rec.half_w + rec.vx;
    *sy = (a[POS + 1] * inv_w + 1.0f) * rec.half_h + rec.vy;
    float depth = rec.depth_offset + a[POS + 2] * inv_w * rec.depth_scale;
    float xn = *sx / float(d.width) * 2.0f - 1.0f, yn = *sy / float(d.height) * 2.0f - 1.0f;
    o.pos[0] = xn * w, o.pos[1] = yn * w, o.pos[2] = 0.5f * w, o.pos[3] = w;
    for (int c = 0; c < 4; c++) o.color[c] = a[COLOR + c];
    o.tc01[0] = a[TEX0], o.tc01[1] = a[TEX0 + 1], o.tc01[2] = a[TEX1], o.tc01[3] = a[TEX1 + 1];
    o.tc2w[0] = a[TEX2], o.tc2w[1] = a[TEX2 + 1], o.tc2w[2] = a[TEX0_W], o.tc2w[3] = w;
    for (int c = 0; c < 4; c++) o.quat[c] = a[QUAT + c];
    o.view[0] = a[VIEW], o.view[1] = a[VIEW + 1], o.view[2] = a[VIEW + 2], o.view[3] = depth * w;
}

inline bool culled(float x0, float y0, float x1, float y1, float x2, float y2) {
    // como o setup() do rasterizador: modo 1 mantem os horarios, 2 os anti-horarios (y para cima)
    float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    return (rec.cull == 1 && area >= 0) || (rec.cull == 2 && area <= 0) || area == 0;
}

// fecha o desenho atual e abre outro igual (indices de 16 bits nao alcancam mais vertices)
void split_draw() {
    if (rec.d.icount) recording->draws.push_back(rec.d);
    rec.d.first = uint32_t(recording->verts.size());
    rec.d.count = 0;
    rec.d.ifirst = uint32_t(recording->indices.size());
    rec.d.icount = 0;
}
}  // namespace

void triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2) {
    if (rec.skip) return;
    GpuVertex g[3];
    float sx[3], sy[3];
    to_gpu(v0, g[0], &sx[0], &sy[0]);
    to_gpu(v1, g[1], &sx[1], &sy[1]);
    to_gpu(v2, g[2], &sx[2], &sy[2]);
    if (culled(sx[0], sy[0], sx[1], sy[1], sx[2], sy[2])) return;
    if (rec.d.count + 3 > 65535) split_draw();
    DrawRec &d = rec.d;
    for (int i = 0; i < 3; i++) {
        recording->verts.push_back(g[i]);
        recording->indices.push_back(uint16_t(d.count++));
    }
    d.icount += 3;
}

void mesh_vertex(const Vertex &v, MeshVertex &m) {
    float sx, sy;
    to_gpu(v, *(GpuVertex *)m.g, &sx, &sy);
    m.sx = sx, m.sy = sy;
    const float *p = &v.a[POS];
    uint32_t o = 0;  // os 7 planos de recorte do PICA (raster.cpp)
    if (p[3] - p[0] < 0) o |= 1;
    if (p[3] + p[0] < 0) o |= 2;
    if (p[3] - p[1] < 0) o |= 4;
    if (p[3] + p[1] < 0) o |= 8;
    if (-p[2] < 0) o |= 16;
    if (p[3] + p[2] < 0) o |= 32;
    if (p[3] - 1e-5f < 0) o |= 64;
    m.outside = o;
}

void add_mesh(const MeshVertex *m, const Vertex *full, uint32_t count, const uint32_t *tri, uint32_t ntri) {
    if (rec.skip || !count) return;
    if (rec.d.count + count > 65535) split_draw();
    if (count > 65535) {  // malha enorme: triangulo a triangulo
        for (uint32_t t = 0; t < ntri; t++) draw_triangle(full[tri[3 * t]], full[tri[3 * t + 1]], full[tri[3 * t + 2]]);
        return;
    }
    DrawRec &d = rec.d;
    uint32_t base = d.count, first = d.first;
    size_t at = recording->verts.size();
    recording->verts.resize(at + count);
    for (uint32_t i = 0; i < count; i++) memcpy(&recording->verts[at + i], m[i].g, sizeof(GpuVertex));
    d.count += count;
    for (uint32_t t = 0; t < ntri; t++) {
        uint32_t a = tri[3 * t], b = tri[3 * t + 1], c = tri[3 * t + 2];
        uint32_t oa = m[a].outside, ob = m[b].outside, oc = m[c].outside;
        if (oa & ob & oc) continue;  // inteiro fora de um plano
        if ((oa | ob | oc) || rec.d.first != first) {  // cruza a borda (ou o desenho foi dividido): recortador de sempre
            draw_triangle(full[a], full[b], full[c]);
            continue;
        }
        if (culled(m[a].sx, m[a].sy, m[b].sx, m[b].sy, m[c].sx, m[c].sy)) continue;
        recording->indices.push_back(uint16_t(base + a));
        recording->indices.push_back(uint16_t(base + b));
        recording->indices.push_back(uint16_t(base + c));
        rec.d.icount += 3;
    }
}

uint32_t gpu_program_slow(const FlatProgram *p, const VsLayout &l, uint32_t serial);
uint32_t gpu_program(const FlatProgram *p, const VsLayout &l) {
    // por (programa achatado, entradas/saidas); o mesmo HLSL vindo de outra chave reaproveita o compilado
    static std::map<std::string, uint32_t> by_key, by_source;
    uint32_t serial = flat_serial(p);
    // Teste 13: os ultimos pedidos sem montar string nem consultar o mapa (~10.000 desenhos por segundo no mapa)
    struct Recent {
        uint32_t serial, id;
        VsLayout l;
        bool used;
    };
    static Recent recent[8];
    static uint32_t recent_next = 0;
    for (int i = 0; i < 8; i++)
        if (recent[i].used && recent[i].serial == serial && memcmp(&recent[i].l, &l, sizeof(l)) == 0) return recent[i].id;
    uint32_t found = gpu_program_slow(p, l, serial);
    Recent &r = recent[recent_next++ & 7];
    r.serial = serial, r.id = found, r.l = l, r.used = true;
    return found;
}

uint32_t gpu_program_slow(const FlatProgram *p, const VsLayout &l, uint32_t serial) {
    static std::map<std::string, uint32_t> by_key, by_source;
    std::string key((const char *)&serial, sizeof(serial));
    key.append((const char *)&l, sizeof(l));
    std::map<std::string, uint32_t>::iterator it = by_key.find(key);
    if (it != by_key.end()) return it->second;
    uint32_t id = 0;
    std::string src = flat_hlsl(p, l);
    if (!src.empty()) {
        std::map<std::string, uint32_t>::iterator s = by_source.find(src);
        if (s != by_source.end()) {
            id = s->second;
        } else {
            std::vector<uint8_t> code;
            uint64_t t0 = os::now_ns();
            diag::set("gpu: compilando vertex shader do PICA", vs_program_count + 1);
            bool ok = vs_program_count < MAX_VS_PROGRAMS && compile(src.c_str(), "vs_3_0", code);
            diag::set("gpu: vertex shader compilado", vs_program_count + 1);
#if !defined(_XBOX)
            // NSMB2_DUMP_HLSL: grava o HLSL de cada programa (pasta de dados), para estudar a compilacao
            if (getenv("NSMB2_DUMP_HLSL")) {
                char name[48];
                _snprintf(name, sizeof(name), "vs_pica_%03u.hlsl", vs_program_count + 1);
                name[sizeof(name) - 1] = 0;
                FILE *f = fopen(os::join(os::data_dir(), name).c_str(), "wb");
                if (f) fwrite(src.data(), 1, src.size(), f), fclose(f);
            }
#endif
            if (ok) {
                VsProgram *v = new VsProgram;
                v->code.swap(code);
                v->vs = nullptr;
                vs_programs[vs_program_count] = v;
                id = ++vs_program_count;  // publicado antes do lote que o usa (a fila tem trava)
            } else {
                LOG("gpu: vertex shader do PICA nao compilou; fica na CPU:\n%s", src.c_str());
            }
            LOG("gpu: vertex shader do PICA %u compilado em %.1f ms (%u entradas, %u bytes de HLSL)", id,
                (os::now_ns() - t0) / 1e6, l.input_count, unsigned(src.size()));
            by_source[src] = id;
        }
    }
    by_key[key] = id;
    return id;
}

float *add_shaded(uint32_t program, uint32_t inputs, uint32_t count, const uint32_t *tri, uint32_t ntri,
                  const Vec4 *fixed) {
    if (rec.skip || !count || !ntri || !inputs || inputs > 16 || count > 65535) return nullptr;
    if (rec.d.icount) recording->draws.push_back(rec.d);  // o desenho da CPU aberto vai antes (ordem)
    // Teste 18: o registro (~1,8 KB) e copiado uma vez, direto para o lote (antes: copia local e depois outra no vetor)
    recording->draws.push_back(rec.d);
    DrawRec &d = recording->draws.back();
    d.vs = program, d.inputs = inputs, d.cull = rec.cull;
    d.first = 0, d.count = count;
    d.raw_first = uint32_t(recording->raw.n);
    float *dst = recording->raw.grow(size_t(count) * inputs * 4);
    memcpy(d.fixedv, fixed, sizeof(d.fixedv));
    d.ifirst = uint32_t(recording->indices.size());
    d.icount = ntri * 3;
    recording->indices.resize(recording->indices.size() + d.icount);
    uint16_t *ix = &recording->indices[d.ifirst];
    for (uint32_t i = 0; i < d.icount; i++) ix[i] = uint16_t(tri[i]);
    // constantes: retrato novo so quando o jogo escreveu alguma desde o ultimo deste lote
    if (rec.uni_index < 0 || rec.uni_version != vs_float_version) {
        size_t at = recording->uniforms.size();
        const float *f = &vs.f[0][0];
        recording->uniforms.insert(recording->uniforms.end(), f, f + 384);  // Teste 18: sem zerar antes de copiar
        rec.uni_index = int(at / 384), rec.uni_version = vs_float_version;
    }
    d.uni = rec.uni_index;
    // como o to_gpu: x_d3d*w = x*A + w*B (viewport, superficie e meio pixel do D3D9); profundidade*w = z*escala + w*vies
    float W = float(d.width), H = float(d.height);
    d.vsk[0] = 2.0f * rec.half_w / W;
    d.vsk[1] = (2.0f * rec.half_w + 2.0f * rec.vx) / W - 1.0f - 1.0f / W;
    d.vsk[2] = 2.0f * rec.half_h / H;
    d.vsk[3] = (2.0f * rec.half_h + 2.0f * rec.vy) / H - 1.0f + 1.0f / H;
    d.vsk[4] = rec.depth_scale, d.vsk[5] = rec.depth_offset;
    d.vp[0] = rec.vx, d.vp[1] = rec.vy, d.vp[2] = rec.vx + 2.0f * rec.half_w, d.vp[3] = rec.vy + 2.0f * rec.half_h;
    // reabre o desenho da CPU (triangulos recortados ou do modo imediato que vierem depois)
    rec.d.first = uint32_t(recording->verts.size());
    rec.d.count = 0;
    rec.d.ifirst = uint32_t(recording->indices.size());
    rec.d.icount = 0;
    return dst;
}

bool skipping() { return rec.skip; }

float *raw_base() { return recording ? recording->raw.p : nullptr; }

void end_draw() {
    if (rec.skip || !rec.d.icount) return;
    recording->draws.push_back(rec.d);
}

void flush() {
    run_deferred_raw();  // Teste 13: os atributos adiados vao para o lote antes de ele sair
    if (!recording || recording->draws.empty()) return;
    {
        os::Lock lk(*range_lock);
        for (size_t i = 0; i < recording->draws.size(); i++) {
            const DrawRec &d = recording->draws[i];
            for (int k = 0; k < 2; k++) {
                bool depth = k == 1;
                if (depth ? !d.depth_on : !d.color_on) continue;
                uint32_t addr = depth ? d.depth_addr : d.color_addr;
                uint32_t bpp = depth ? (d.depth_format == 0 ? 2 : d.depth_format == 3 ? 4 : 3) : fb_bpp(d.color_format);
                uint32_t size = d.width * d.height * bpp;
                size_t r = 0;
                while (r < ranges.size() && !(ranges[r].addr == addr && ranges[r].size == size && ranges[r].depth == depth)) r++;
                if (r == ranges.size()) {
                    Range n = {addr, size, false, depth, d.width, d.height, depth ? d.depth_format : d.color_format};
                    ranges.push_back(n);
                }
                if (!depth) ranges[r].dirty = true;
            }
        }
    }
    Job j;
    memset(&j, 0, sizeof(j));
    j.type = JOB_BATCH;
    j.batch = recording;
    push(j);
    recording = new_batch();
    rec.lut_index = -1;
    rec.uni_index = -1;
}

// enderecos do GX podem ser virtuais ou fisicos; as superficies guardam o fisico
uint32_t to_phys(uint32_t a) {
    if (a >= mem::VRAM_BASE && a < mem::VRAM_BASE + mem::VRAM_SIZE) return a - mem::VRAM_BASE + 0x18000000;
    if (a >= mem::LINEAR_BASE && a < mem::LINEAR_BASE + 0x08000000) return a - mem::LINEAR_BASE + 0x20000000;
    return a;
}

void memory_filled(uint32_t start, uint32_t end, uint32_t value, uint32_t control) {
    if (!g_active || !start || end <= start) return;
    start = to_phys(start), end = to_phys(end);
    {
        // so interessa se for exatamente uma superficie conhecida; a memoria passa a valer (nada a devolver)
        os::Lock lk(*range_lock);
        size_t r = 0;
        while (r < ranges.size() && !(ranges[r].addr == start && ranges[r].addr + ranges[r].size == end)) r++;
        if (r == ranges.size()) return;
        ranges[r].dirty = false;
    }
    Job j;
    memset(&j, 0, sizeof(j));
    j.type = JOB_FILL;
    j.addr = start, j.size = end - start, j.value = value, j.control = control;
    push(j);
}

void before_cpu_read(uint32_t addr, uint32_t size) {
    if (!g_active || !size) return;
    addr = to_phys(addr);
    {
        os::Lock lk(*range_lock);
        bool hit = false;
        for (size_t r = 0; r < ranges.size(); r++)
            if (ranges[r].dirty && addr < ranges[r].addr + ranges[r].size && ranges[r].addr < addr + size) {
                hit = true;
                ranges[r].dirty = false;
            }
        if (!hit) return;
    }
    Job j;
    memset(&j, 0, sizeof(j));
    j.type = JOB_READBACK;
    j.addr = addr, j.size = size;
    submit_wait(j);
}

bool display_transfer(uint32_t in, uint32_t out, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h,
                      uint32_t flags) {
    if (!g_active) return false;
    // so a copia simples (ladrilhado -> linear, sem reducao); o resto continua na CPU
    if ((flags & 0x2A) || ((flags >> 24) & 3) || out_w != in_w || out_h > in_h) return false;
    in = to_phys(in), out = to_phys(out);
    uint32_t out_fmt = (flags >> 12) & 7;
    Job j;
    memset(&j, 0, sizeof(j));
    {
        os::Lock lk(*range_lock);
        size_t r = 0;
        while (r < ranges.size() &&
               !(!ranges[r].depth && ranges[r].dirty && in >= ranges[r].addr && in < ranges[r].addr + ranges[r].size))
            r++;
        if (r == ranges.size()) return false;
        const Range &R = ranges[r];
        uint32_t row_bytes = R.width * fb_bpp(R.format);
        if (R.width != in_w || (in - R.addr) % row_bytes) return false;
        j.addr = R.addr, j.width = R.width, j.height = R.height, j.format = R.format;
        j.row0 = (in - R.addr) / row_bytes;
        j.rows = std::min(out_h, R.height - j.row0);
        size_t o = 0;
        while (o < lcd_outs.size() && lcd_outs[o].out != out) o++;
        if (o == lcd_outs.size()) {
            LcdOut n = {out, 0, 0, uint32_t(lcd_outs.size() + 1)};
            lcd_outs.push_back(n);
        }
        lcd_outs[o].row_bytes = out_w * fb_bpp(out_fmt);
        lcd_outs[o].bytes = lcd_outs[o].row_bytes * out_h;
        j.id = lcd_outs[o].id;
    }
    j.type = JOB_LCD_COPY;
    j.flip = flags & 1;
    push(j);
    return true;
}

bool lcd_source(uint32_t addr, uint32_t stride, uint32_t *id, uint32_t *row0) {
    if (!g_active) return false;
    addr = to_phys(addr);
    os::Lock lk(*range_lock);
    for (size_t o = 0; o < lcd_outs.size(); o++) {
        const LcdOut &l = lcd_outs[o];
        if (addr < l.out || addr >= l.out + l.bytes || !l.row_bytes) continue;
        if (stride && stride != l.row_bytes) return false;
        *id = l.id;
        *row0 = (addr - l.out) / l.row_bytes;
        return true;
    }
    return false;
}

void *lcd_texture(uint32_t id, uint32_t *w, uint32_t *h, uint32_t *k) {
    std::map<uint32_t, LcdImage>::iterator it = lcd_images.find(id);
    if (it == lcd_images.end()) return nullptr;
    *w = it->second.w, *h = it->second.h;
    if (k) *k = it->second.k;
    return it->second.tex;
}

void read_lcd(uint32_t id, uint32_t row0, int width, uint32_t *out) {
    Job j;
    memset(&j, 0, sizeof(j));
    j.type = JOB_LCD_READ;
    j.id = id, j.row0 = row0, j.width = uint32_t(width), j.out = out;
    submit_wait(j);
}

}  // namespace gpu
}  // namespace pica
