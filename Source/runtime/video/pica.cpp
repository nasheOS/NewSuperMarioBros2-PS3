// Processador de comandos do PICA200: escritas de registradores vindas das listas de comandos, envio de shaders,
// leitura de vertices, vertex shader e montagem de primitivas; os triangulos vao para raster.cpp.
//
// Portado de runtime/src/video/pica.cpp do Clockwork (MIT, (c) 2026 watchmakerers), so o caminho de software, com
// as otimizacoes do NSMB2 Recompiled (MIT, Okxmir) que valem para ele: mapa de saida compacto, cache de vertices
// so em desenhos indexados, sombreamento paralelo dos desenhos grandes. Big-endian: as palavras da lista de
// comandos e os atributos float sao lidos como little-endian (no PC o mesmo codigo vira memcpy).
#include "../core/diag.h"
#include "internal.h"
#include "gpu.h"
#include "pica.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../core/os.h"
#include "../core/pool.h"
#if defined(_XBOX)
#include <PPCIntrinsics.h>
#endif

namespace pica {

uint32_t regs[REG_COUNT];
ShaderSetup vs;
uint32_t vs_revision = 0;
uint32_t vs_float_version = 0;
uint32_t lighting_lut[24][256];
uint32_t lighting_lut_version = 0;
uint32_t fog_lut[128];
uint32_t fog_lut_version = 0;
uint32_t lut_dirty_tables = 0x1FFFFFF;  // no comeco todas

uint32_t to_virtual(uint32_t paddr) {
    if (paddr >= 0x18000000 && paddr < 0x18000000 + mem::VRAM_SIZE) return paddr - 0x18000000 + mem::VRAM_BASE;
    if (paddr >= 0x20000000 && paddr < 0x28000000) return paddr - 0x20000000 + mem::LINEAR_BASE;
    return 0;
}

uint8_t *phys(uint32_t paddr, uint32_t size) {
    uint32_t v = to_virtual(paddr);
    if (!v) return nullptr;
    if (!size) return mem::ptr(v);
    for (uint32_t page = mem::page_down(v); page < v + size; page += mem::PAGE)
        if (!mem::is_committed(page)) return nullptr;
    return mem::ptr(v);
}

// Teste 13: carimbo por pagina de 4 KB da VRAM. Toda escrita do host na VRAM (DMA, preenchimento, transferencias,
// devolucao da GPU) carimba as paginas com um contador; a thread do D3D so confere de novo uma textura da VRAM cujas
// paginas tem carimbo mais novo que a ultima conferencia (antes: hash de cada textura a cada lote, 140 MB/s na fase)
namespace {
const uint32_t VRAM_PAGES = 0x00600000 / 4096;
uint32_t g_vram_stamp[VRAM_PAGES];
uint32_t g_vram_serial = 1;
os::Mutex g_vram_lock;
bool vram_offset(uint32_t addr, uint32_t *off) {
    if (addr >= 0x18000000 && addr < 0x18600000) return *off = addr - 0x18000000, true;
    if (addr >= mem::VRAM_BASE && addr < mem::VRAM_BASE + mem::VRAM_SIZE) return *off = addr - mem::VRAM_BASE, true;
    return false;
}
}  // namespace

void vram_written(uint32_t addr, uint32_t size) {
    uint32_t off;
    if (!size || !vram_offset(addr, &off)) return;
    uint32_t end = std::min<uint32_t>(0x00600000, off + std::min<uint32_t>(size, 0x00600000));
    os::Lock lk(g_vram_lock);
    uint32_t s = ++g_vram_serial;
    for (uint32_t p = off / 4096; p * 4096 < end; p++) g_vram_stamp[p] = s;
}

bool vram_changes(uint32_t paddr, uint32_t size, uint32_t seen, uint32_t *now, uint32_t *lo, uint32_t *hi) {
    uint32_t off;
    if (!size || !vram_offset(paddr, &off) || off + size > 0x00600000) return false;
    os::Lock lk(g_vram_lock);
    *now = g_vram_serial;
    uint32_t first = ~0u, last = 0;
    for (uint32_t p = off / 4096; p * 4096 < off + size; p++)
        if (g_vram_stamp[p] > seen) {
            if (first == ~0u) first = p;
            last = p;
        }
    if (first == ~0u) {
        *lo = *hi = 0;
    } else {
        *lo = first * 4096 > off ? first * 4096 - off : 0;
        *hi = std::min(size, (last + 1) * 4096 - off);
    }
    return true;
}

namespace {

Timing timing;  // so a thread que dirige a GPU mexe (o gsp serializa)
os::Pool *g_pool = nullptr;

os::Pool *pool() {
    if (!g_pool) {
#if defined(_XBOX)
        // quem chama (a lista da GPU, na hardware thread 4 desde o teste 12) + 3, 5 e 1. O 0 fica so com a thread do
        // D3D (uma faixa ali atrasava a rodada inteira); o 2 com o codigo do jogo
        static const int hw[4] = {-1, 3, 5, 1};
        g_pool = os::make_pool(4, hw, "pica");
#elif defined(_PS3)
        // PPU: un solo hilo hardware; el pool de 1 via ejecuta en la thread llamadora.
        g_pool = os::make_pool(1, nullptr, "pica");
#else
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int lanes = clampv(int(si.dwNumberOfProcessors) - 1, 1, 8);
        const char *env = getenv("NSMB2_LANES");
        if (env && atoi(env) > 0) lanes = clampv(atoi(env), 1, 16);
        g_pool = os::make_pool(lanes, nullptr, "pica");
#endif
        LOG("pica: %d faixas de trabalho", os::pool_lanes(g_pool));
    }
    return g_pool;
}

// ---- envio de uniformes e do programa ----

uint32_t float_buffer[4];
int float_words = 0;
uint32_t fixed_buffer[3];
int fixed_words = 0;

// valores fixos dos atributos (sem array) e o vertice em construcao no modo imediato
Vec4 fixed_attr[16];
Vec4 immediate[16];
int immediate_count = 0;

// quatro f24 em tres palavras (w nos bits altos da primeira)
Vec4 unpack_f24x4(const uint32_t *w) {
    return vec4(f24(w[2] & 0xFFFFFF), f24(((w[1] & 0xFFFF) << 8) | (w[2] >> 24)),
                f24(((w[0] & 0xFF) << 16) | (w[1] >> 16)), f24(w[0] >> 8));
}

void write_float_uniform(uint32_t value) {
    bool f32 = (regs[VS_FLOAT_INDEX] >> 31) != 0;
    float_buffer[float_words++] = value;
    if (float_words < (f32 ? 4 : 3)) return;
    float_words = 0;
    uint32_t index = regs[VS_FLOAT_INDEX] & 0xFF;
    Vec4 v;
    if (f32) {
        for (int i = 0; i < 4; i++) v[i] = bits_float(float_buffer[3 - i]);
    } else {
        v = unpack_f24x4(float_buffer);
    }
    if (index < 96) vs.f[index] = v, vs_float_version++;
    regs[VS_FLOAT_INDEX] = (regs[VS_FLOAT_INDEX] & ~0xFFu) | ((index + 1) & 0xFF);
}

// ---- leitura de vertices ----

struct AttrSource {
    const uint8_t *data;
    uint32_t stride, type, count;
};

uint32_t attr_type_size(uint32_t type) { return type == 3 ? 4 : type == 2 ? 2 : 1; }

// Teste 12: no Xenon int -> float passa pela memoria (load-hit-store, ~40 ciclos cada); os atributos dos vertices
// eram milhoes por segundo. Tabelas de 256 floats dao o mesmo valor exato: byte com e sem sinal, e o int16 como
// alto * 256 + baixo (soma exata em float). Os floats vao como bits, sem passar por registrador de float.
struct AttrTables {
    float s8[256], u8[256], hi[256];
    AttrTables() {
        for (int b = 0; b < 256; b++) s8[b] = float(int8_t(b)), u8[b] = float(b), hi[b] = float(int8_t(b)) * 256.0f;
    }
};
const AttrTables g_attr;

inline void decode_attr(uint32_t type, uint32_t count, const uint8_t *p, float *v) {
    switch (type) {
    case 0:
        for (uint32_t c = 0; c < count; c++) v[c] = g_attr.s8[p[c]];
        break;
    case 1:
        for (uint32_t c = 0; c < count; c++) v[c] = g_attr.u8[p[c]];
        break;
    case 2:
        for (uint32_t c = 0; c < count; c++) v[c] = g_attr.hi[p[2 * c + 1]] + g_attr.u8[p[2 * c]];
        break;
    default:
        for (uint32_t c = 0; c < count; c++) {
            uint32_t w = le32(p + 4 * c);
            memcpy(v + c, &w, 4);
        }
    }
}

struct VertexLoader {
    AttrSource attrs[12];
    uint32_t attr_count, fixed_mask;

    VertexLoader() {
        memset(attrs, 0, sizeof(attrs));
        uint32_t base = (regs[ATTR_BASE] & 0x1FFFFFFE) << 3;
        uint64_t formats = regs[ATTR_FORMAT_LO] | (uint64_t(regs[ATTR_FORMAT_HI] & 0xFFFF) << 32);
        fixed_mask = (regs[ATTR_FORMAT_HI] >> 16) & 0xFFF;
        attr_count = (regs[ATTR_FORMAT_HI] >> 28) + 1;
        for (uint32_t l = 0; l < 12; l++) {
            const uint32_t *r = &regs[ATTR_LOADER + 3 * l];
            uint32_t comps = r[2] >> 28, stride = (r[2] >> 16) & 0xFF;
            uint64_t list = r[1] | (uint64_t(r[2] & 0xFFFF) << 32);
            uint32_t offset = 0;
            for (uint32_t c = 0; c < comps; c++) {
                uint32_t attr = uint32_t(list >> (4 * c)) & 0xF;
                if (attr >= 12) {  // preenchimento de 4, 8, 12 ou 16 bytes
                    offset += (attr - 11) * 4;
                    continue;
                }
                uint32_t f = uint32_t(formats >> (4 * attr)) & 0xF, type = f & 3, count = (f >> 2) + 1;
                uint32_t size = attr_type_size(type);
                offset = (offset + size - 1) & ~(size - 1);
                AttrSource &a = attrs[attr];
                a.stride = stride, a.type = type, a.count = count;
                uint32_t v = to_virtual(base + r[0] + offset);
                a.data = v && mem::is_committed(mem::page_down(v)) ? mem::ptr(v) : nullptr;
                offset += size * count;
            }
        }
    }

#if defined(_XBOX)
    // Teste 13: busca antecipada do vertice que vem adiante (o Xenon e em ordem e para a cada falta de cache)
    void prefetch(uint32_t i, uint32_t index) const { __dcbt(0, attrs[i].data + size_t(index) * attrs[i].stride); }
#endif

    // a entrada `i` tem array (senao e o valor fixo do desenho)
    bool streamed(uint32_t i) const { return i < attr_count && i < 12 && !((fixed_mask >> i) & 1) && attrs[i].data; }

    void read_one(uint32_t i, uint32_t index, float *v) const {
        const AttrSource &a = attrs[i];
        v[0] = 0, v[1] = 0, v[2] = 0, v[3] = 1;
        decode_attr(a.type, a.count, a.data + size_t(index) * a.stride, v);
    }

    void read(uint32_t index, Vec4 out[16]) const {
        for (uint32_t i = 0; i < attr_count && i < 12; i++) {
            const AttrSource &a = attrs[i];
            if (((fixed_mask >> i) & 1) || !a.data) {
                out[i] = fixed_attr[i];
                continue;
            }
            Vec4 v = vec4(0, 0, 0, 1);
            decode_attr(a.type, a.count, a.data + size_t(index) * a.stride, v.v);
            out[i] = v;
        }
    }
};

// ---- vertex shader e montagem ----

// saidas do shader -> semanticas, pelos registradores do mapa de saida (forma compacta do NSMB2 Recompiled)
struct OutputMap {
    struct Component {
        uint8_t reg, channel, semantic;
    };
    Component components[28];
    uint32_t component_count;
    uint8_t input_registers[16];
    uint32_t input_count;

    OutputMap() {
        component_count = 0;
        uint32_t mask = regs[VS_OUTPUT_MASK] & 0xFFFF;
        input_count = (regs[VS_INPUT_CONFIG] & 0xF) + 1;
        uint64_t input_map = regs[VS_INPUT_MAP_LO] | (uint64_t(regs[VS_INPUT_MAP_HI]) << 32);
        for (uint32_t i = 0; i < input_count; i++) input_registers[i] = uint8_t((input_map >> (4 * i)) & 0xF);
        uint32_t count = regs[VS_OUTPUT_COUNT] & 7, reg = 0;
        for (uint32_t k = 0; k < count; k++) {
            while (reg < 16 && !((mask >> reg) & 1)) reg++;
            if (reg >= 16) break;
            uint32_t m = regs[VS_OUTPUT_MAP + k];
            for (uint32_t c = 0; c < 4; c++) {
                uint32_t sem = (m >> (8 * c)) & 0x1F;
                if (sem < SEMANTIC_COUNT && component_count < 28) {
                    Component &e = components[component_count++];
                    e.reg = uint8_t(reg), e.channel = uint8_t(c), e.semantic = uint8_t(sem);
                }
            }
            reg++;
        }
    }

    void layout(VsLayout &l) const {
        memset(&l, 0, sizeof(l));
        l.input_count = uint8_t(input_count);
        memcpy(l.input_registers, input_registers, input_count);
        l.component_count = uint8_t(component_count);
        for (uint32_t i = 0; i < component_count; i++)
            l.comp[i][0] = components[i].reg, l.comp[i][1] = components[i].channel, l.comp[i][2] = components[i].semantic;
    }
};

const FlatProgram *current_flat = nullptr;
// NSMB2_INTERPRET_VERTEX (PC): forca o interpretador, para comparar
bool getenv_interpret() {
#if defined(_XBOX)
    return false;
#else
    static const bool on = getenv("NSMB2_INTERPRET_VERTEX") != nullptr;
    return on;
#endif
}  // fixado em draw() antes de repartir entre as faixas

Vertex shade(const Vec4 attrs[16], const OutputMap &map) {
    Vec4 in[16], out[16];
    memset(in, 0, sizeof(in));
    memset(out, 0, sizeof(out));
    for (uint32_t i = 0; i < map.input_count; i++) in[map.input_registers[i]] = attrs[i];
    if (current_flat) {
        run_flat(current_flat, vs, in, out);
#if !defined(_XBOX)
        // NSMB2_VERIFY_VERTEX: confere o achatado contra o interpretador, bit a bit (como o port de PC faz com o JIT)
        static const bool verify = getenv("NSMB2_VERIFY_VERTEX") != nullptr;
        if (verify) {
            Vec4 expected[16];
            memset(expected, 0, sizeof(expected));
            run_shader(vs, regs[VS_ENTRY] & 0xFFFF, in, expected);
            static volatile LONG checked = 0, bad = 0;
            LONG c = InterlockedIncrement(&checked);
            if (memcmp(expected, out, sizeof(expected)) != 0 && InterlockedIncrement(&bad) <= 5)
                LOG("vs: achatado difere do interpretador na entrada %#x", regs[VS_ENTRY] & 0xFFFF);
            if (c % 1000000 == 0) LOG("vs: %ld vertices conferidos, %ld diferentes", (long)c, (long)bad);
        }
#endif
    } else {
        run_shader(vs, regs[VS_ENTRY] & 0xFFFF, in, out);
    }
    Vertex v;
    memset(&v, 0, sizeof(v));
    for (uint32_t i = 0; i < map.component_count; i++) {
        const OutputMap::Component &c = map.components[i];
        v.a[c.semantic] = out[c.reg][c.channel];
    }
    // cores presas em [0, 1] pela magnitude (fmin: NaN vira 1)
    for (int c = 0; c < 4; c++) v.a[COLOR + c] = fminf_(fabsf(v.a[COLOR + c]), 1.0f);
    return v;
}

// listas, tiras e leques de triangulos; nas tiras alterna qual vertice guardado e trocado, para todo triangulo
// manter o mesmo sentido
struct Assembler {
    Vertex buffer[2];
    int next;
    bool ready;  // dois vertices guardados (tira/leque)
    int list_count;

    Assembler() : next(0), ready(false), list_count(0) {}
    void reset() { next = 0, ready = false, list_count = 0; }

    void push(const Vertex &v) {
        uint32_t topology = (regs[PRIMITIVE_CONFIG] >> 8) & 3;
        if (topology == 1 || topology == 2) {
            if (ready) draw_triangle(buffer[0], buffer[1], v);
            buffer[next] = v;
            ready |= next == 1;
            next = topology == 1 ? 1 - next : 1;
            return;
        }
        // lista (e a topologia do geometry shader, tratada como lista sem GS)
        if (list_count < 2) {
            buffer[list_count++] = v;
            return;
        }
        draw_triangle(buffer[0], buffer[1], v);
        list_count = 0;
    }
} assembler;

#if !defined(_XBOX)
void profile_shader(uint32_t entry, uint32_t n) {
    static std::map<uint64_t, uint64_t> seen;  // chave -> vertices
    uint64_t h = 1469598103934665603ull ^ entry;
    for (int i = 0; i < 4096; i++) h = (h ^ vs.code[i]) * 1099511628211ull;
    for (int i = 0; i < 128; i++) h = (h ^ vs.swizzle[i]) * 1099511628211ull;
    uint64_t &count = seen[h];
    bool first = count == 0;
    count += n;
    if (!first) {
        static uint64_t total = 0;
        if (((total += n) % 2000000) < n) {
            for (std::map<uint64_t, uint64_t>::iterator it = seen.begin(); it != seen.end(); ++it)
                LOG("vs-perfil: programa %016llx: %llu vertices", (unsigned long long)it->first, (unsigned long long)it->second);
        }
        return;
    }
    // percorre a partir da entrada ate o END, contando instrucoes e o tipo de fluxo
    std::set<uint32_t> ops;
    uint32_t pc = entry, count_ins = 0;
    bool rel = false;
    for (int steps = 0; steps < 4096; steps++, pc++) {
        uint32_t ins = vs.code[pc & 4095], op = ins >> 26;
        count_ins++;
        if (op >= 0x20 && op < 0x2E) ops.insert(op);
        if (op == 0x12) ops.insert(op);
        if (op < 0x20 && ((ins >> 19) & 3)) rel = true;
        if (op == 0x22) break;
    }
    std::string flow;
    for (std::set<uint32_t>::iterator it = ops.begin(); it != ops.end(); ++it) {
        char b[8];
        _snprintf(b, sizeof(b), " %02x", *it);
        flow += b;
    }
    LOG("vs-perfil: novo programa %016llx entrada %#x, %u instrucoes ate o END, enderecamento relativo %d, fluxo:%s, "
        "bools %04x, ints %08x %08x %08x %08x",
        (unsigned long long)h, entry, count_ins, rel, flow.c_str(), vs.b, regs[VS_INT], regs[VS_INT + 1], regs[VS_INT + 2],
        regs[VS_INT + 3]);
}
#endif

// desenhos grandes: cada vertice distinto sombreado uma vez, repartido entre as faixas
struct ShadeJob {
    const VertexLoader *loader;
    const OutputMap *map;
    const uint32_t *unique;
    Vertex *shaded;
    size_t count;
};

void shade_lane(int lane, int lanes, void *arg) {
    ShadeJob *j = (ShadeJob *)arg;
    size_t per = (j->count + size_t(lanes) - 1) / size_t(lanes);
    size_t begin = std::min(j->count, per * size_t(lane)), end = std::min(j->count, begin + per);
    Vec4 attrs[16];
    memset(attrs, 0, sizeof(attrs));
    for (size_t k = begin; k < end; k++) {
        j->loader->read(j->unique[k], attrs);
        j->shaded[k] = shade(attrs, *j->map);
    }
}

// caminho de GPU: vertices unicos sombreados e projetados em paralelo
struct MeshJob {
    const VertexLoader *loader;
    const OutputMap *map;
    const uint32_t *unique;
    Vertex *full;
    gpu::MeshVertex *mesh;
    size_t count;
};

void mesh_lane(int lane, int lanes, void *arg) {
    MeshJob *j = (MeshJob *)arg;
    size_t per = (j->count + size_t(lanes) - 1) / size_t(lanes);
    size_t begin = std::min(j->count, per * size_t(lane)), end = std::min(j->count, begin + per);
    Vec4 attrs[16];
    memset(attrs, 0, sizeof(attrs));
    for (size_t k = begin; k < end; k++) {
        j->loader->read(j->unique[k], attrs);
        j->full[k] = shade(attrs, *j->map);
        gpu::mesh_vertex(j->full[k], j->mesh[k]);
    }
}

// Etapa 5: so os atributos decodificados (um float4 por entrada do shader); o vertex shader roda na GPU
struct RawJob {
    const VertexLoader *loader;
    const uint32_t *unique;
    float *out;
    uint32_t inputs;  // entradas com array, na ordem
    uint8_t which[16];
    size_t count;
};

void raw_lane(int lane, int lanes, void *arg) {
    RawJob *j = (RawJob *)arg;
    size_t per = (j->count + size_t(lanes) - 1) / size_t(lanes);
    size_t begin = std::min(j->count, per * size_t(lane)), end = std::min(j->count, begin + per);
    float *o = j->out + begin * j->inputs * 4;
    for (size_t k = begin; k < end; k++) {
#if defined(_XBOX)
        if (k + 6 < end)
            for (uint32_t e = 0; e < j->inputs; e++) j->loader->prefetch(j->which[e], j->unique[k + 6]);
#endif
        for (uint32_t e = 0; e < j->inputs; e++, o += 4) j->loader->read_one(j->which[e], j->unique[k], o);
    }
}

// Teste 13: a decodificacao dos atributos crus fica para o fim da lista e roda de uma vez nas faixas do pool. Antes
// cada desenho com menos de 4.096 vertices unicos decodificava sozinho na thread da lista (no mapa, ~10.000 desenhos
// por segundo de ~80 vertices: 271 ms/s numa thread so no console). A GPU real tambem le os vertices durante a lista;
// o jogo nao mexe neles antes do fim dela. O destino e guardado como deslocamento (o buffer do lote pode crescer)
struct DeferredRaw {
    VertexLoader loader;
    uint32_t inputs;
    uint8_t which[16];
    size_t first, count;  // indices em g_deferred_index
    size_t start;         // posicao do primeiro vertice na ordem de todos os adiados
    size_t out;           // deslocamento (floats) no buffer cru do lote
};
std::vector<DeferredRaw> g_deferred;
std::vector<uint32_t> g_deferred_index;
size_t g_deferred_vertices = 0;
float *g_deferred_base = nullptr;

void deferred_lane(int lane, int lanes, void *) {
    size_t total = g_deferred_vertices, per = (total + size_t(lanes) - 1) / size_t(lanes);
    size_t begin = std::min(total, per * size_t(lane)), end = std::min(total, begin + per);
    if (begin >= end) return;
    size_t lo = 0, hi = g_deferred.size();
    while (hi - lo > 1) {  // ultimo trabalho com start <= begin
        size_t mid = (lo + hi) / 2;
        if (g_deferred[mid].start <= begin) lo = mid;
        else hi = mid;
    }
    for (size_t j = lo; j < g_deferred.size() && g_deferred[j].start < end; j++) {
        const DeferredRaw &d = g_deferred[j];
        size_t a = std::max(begin, d.start) - d.start, b = std::min(end, d.start + d.count) - d.start;
        float *o = g_deferred_base + d.out + a * d.inputs * 4;
        const uint32_t *idx = &g_deferred_index[d.first];
        for (size_t k = a; k < b; k++) {
#if defined(_XBOX)
            if (k + 6 < b)
                for (uint32_t e = 0; e < d.inputs; e++) d.loader.prefetch(d.which[e], idx[k + 6]);
#endif
            for (uint32_t e = 0; e < d.inputs; e++, o += 4) d.loader.read_one(d.which[e], idx[k], o);
        }
    }
}

}  // namespace

void run_deferred_raw() {
    if (g_deferred.empty()) return;
    uint64_t t0 = os::now_ns();
    g_deferred_base = gpu::raw_base();
    if (g_deferred_base) {
        if (g_deferred_vertices >= 256) os::pool_run(pool(), deferred_lane, nullptr);
        else deferred_lane(0, 1, nullptr);
    }
    g_deferred.clear();
    g_deferred_index.clear();
    g_deferred_vertices = 0;
    timing.shade += int64_t(os::now_ns() - t0);
}

namespace {

// NSMB2_VS_CPU (PC) ou o arquivo nsmb2_vs_cpu.txt na pasta do jogo: vertex shader na CPU como antes (comparar)
bool vertex_on_cpu() {
    static int on = -1;
    if (on < 0) {
        std::vector<uint8_t> flag;
        on = os::read_file(os::join(os::data_dir(), "nsmb2_vs_cpu.txt"), flag) ? 1 : 0;
#if !defined(_XBOX)
        if (getenv("NSMB2_VS_CPU")) on = 1;
#endif
        LOG("pica: vertex shader %s", on ? "na CPU (pedido)" : "na GPU quando o programa permite");
    }
    return on != 0;
}

struct CacheEntry {
    uint32_t index;
    Vertex v;
};
CacheEntry cache[256];

void draw(bool indexed) {
    uint64_t t0 = os::now_ns();
    begin_draw();
    uint64_t t_setup = os::now_ns();
    timing.setup += int64_t(t_setup - t0);
    timing.draws++;
    LOG_GPU("draw%s n=%u topo=%u fb=%08x %ux%u fmt=%u tex0=%08x %ux%u f%u vs=%x", indexed ? "i" : "",
            regs[VERTEX_COUNT], (regs[PRIMITIVE_CONFIG] >> 8) & 3, regs[COLOR_ADDR] << 3, regs[FB_DIM] & 0x7FF,
            ((regs[FB_DIM] >> 12) & 0x3FF) + 1, render_target_format(regs[COLOR_FORMAT]), regs[TEX0_ADDR] << 3,
            (regs[TEX0_DIM] >> 16) & 0x7FF, regs[TEX0_DIM] & 0x7FF, regs[TEX0_FORMAT] & 0xF, regs[VS_ENTRY] & 0xFFFF);
    VertexLoader loader;
    OutputMap map;
    uint32_t n = regs[VERTEX_COUNT];
    current_flat = getenv_interpret() ? nullptr : flat_program(vs, regs[VS_ENTRY] & 0xFFFF, vs_revision);
    // marca: entrada do programa, vertices e se vai achatado (bit 31 = interpretador)
    diag::set("pica: desenho", (regs[VS_ENTRY] & 0xFFFF) << 16 | (n & 0x7FFF) | (current_flat ? 0u : 0x80000000u));
#if !defined(_XBOX)
    // NSMB2_DUMP_VS: perfil dos programas de vertice (decidir CPU x GPU)
    static const bool dump_vs = getenv("NSMB2_DUMP_VS") != nullptr;
    if (dump_vs) profile_shader(regs[VS_ENTRY] & 0xFFFF, n);
#endif
    const uint8_t *indices = nullptr;
    bool wide = (regs[INDEX_BUFFER] >> 31) != 0;
    if (indexed) {
        uint32_t base = (regs[ATTR_BASE] & 0x1FFFFFFE) << 3;
        indices = phys(base + (regs[INDEX_BUFFER] & 0x0FFFFFFF), n * (wide ? 2 : 1));
        if (!indices) {
            LOG("pica: indices fora da memoria da GPU; desenho ignorado");
            return;
        }
    }
    uint32_t offset = regs[VERTEX_OFFSET];
    diag::set("pica: desenho (indices)", n);  // Teste 18: marcas finas para o perfil do console
#define INDEX_AT(i) (indexed ? (wide ? load16(indices + 2 * (i)) : indices[i]) : offset + (i))
    if (gpu::active() && !assembler.ready && !assembler.list_count && !gpu::skipping()) {
        // GPU: cada vertice unico uma vez (faixas), triangulos por indices, recorte so nos que cruzam a borda
        static std::vector<int32_t> slot;
        static std::vector<uint32_t> unique, tris, map_index;
        static std::vector<Vertex> full;
        static std::vector<gpu::MeshVertex> mesh;
        // Teste 18: lacos com ponteiro, um por formato de indice (antes: push_back e o formato decidido a cada
        // indice; ~9% da thread GX no mapa). Desenho sem indices: os vertices ja sao unicos e em ordem
        unique.resize(n ? n : 1);
        map_index.resize(n ? n : 1);
        uint32_t *uq = &unique[0], *mi = &map_index[0];
        size_t u = 0;
        if (!indexed) {
            for (uint32_t i = 0; i < n; i++) uq[i] = offset + i, mi[i] = i;
            u = n;
        } else {
            uint32_t top = 0;
            if (wide)
                for (uint32_t i = 0; i < n; i++) top = std::max(top, load16(indices + 2 * i));
            else
                for (uint32_t i = 0; i < n; i++) top = std::max(top, uint32_t(indices[i]));
            if (top >= slot.size()) slot.resize(top + 1, -1);
            int32_t *sl = &slot[0];
            if (wide) {
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t index = load16(indices + 2 * i);
                    int32_t at = sl[index];
                    if (at < 0) at = sl[index] = int32_t(u), uq[u++] = index;
                    mi[i] = uint32_t(at);
                }
            } else {
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t index = indices[i];
                    int32_t at = sl[index];
                    if (at < 0) at = sl[index] = int32_t(u), uq[u++] = index;
                    mi[i] = uint32_t(at);
                }
            }
        }
        unique.resize(u);
        uint32_t topology = (regs[PRIMITIVE_CONFIG] >> 8) & 3;
        bool strip = topology == 1 || topology == 2;
        // Etapa 5: com programa achatado e sem sobra de lista, o vertex shader roda na GPU
        uint32_t program = 0;
        RawJob job;
        Vec4 fixed[16];
        if (current_flat && (strip || n % 3 == 0) && u <= 65535 && !vertex_on_cpu()) {
            VsLayout l;
            map.layout(l);
            // entradas sem array (atributo fixo, fora da memoria ou alem dos atributos) vao como constantes
            memset(fixed, 0, sizeof(fixed));
            job.inputs = 0;
            for (uint32_t i = 0; i < map.input_count; i++) {
                if (loader.streamed(i)) {
                    job.which[job.inputs++] = uint8_t(i);
                } else {
                    l.fixed_inputs |= uint16_t(1u << i);
                    if (i < loader.attr_count && i < 12) fixed[i] = fixed_attr[i];
                }
            }
            if (job.inputs) program = gpu::gpu_program(current_flat, l);
        }
        if (program) {
            diag::set("pica: desenho (triangulos)", n);
            // Teste 18: lista de triangulos vai direto dos indices remapeados; tira e leque preenchidos por ponteiro
            const uint32_t *tri = mi;
            uint32_t ntri = n / 3;
            if (strip) {
                ntri = n >= 3 ? n - 2 : 0;
                tris.resize(ntri ? size_t(ntri) * 3 : 1);
                uint32_t *t = &tris[0];
                if (ntri) {
                    uint32_t b0 = mi[0], b1 = mi[1];
                    if (topology == 1) {  // tira: alterna o vertice trocado
                        for (uint32_t i = 2; i < n; i++) {
                            uint32_t v = mi[i];
                            t[0] = b0, t[1] = b1, t[2] = v, t += 3;
                            if (i & 1) b1 = v;
                            else b0 = v;
                        }
                    } else {  // leque: o primeiro fica
                        for (uint32_t i = 2; i < n; i++) {
                            uint32_t v = mi[i];
                            t[0] = b0, t[1] = b1, t[2] = v, t += 3;
                            b1 = v;
                        }
                    }
                }
                tri = &tris[0];
            }
            diag::set("pica: desenho (gravacao)", n);
            uint64_t t_s = os::now_ns();
            float *dst = !ntri ? nullptr : gpu::add_shaded(program, job.inputs, uint32_t(u), tri, ntri, fixed);
            timing.record += int64_t(os::now_ns() - t_s);
            if (dst) {  // Teste 13: decodificacao adiada para o fim da lista (run_deferred_raw)
                DeferredRaw dr;
                dr.loader = loader, dr.inputs = job.inputs;
                memcpy(dr.which, job.which, sizeof(dr.which));
                dr.first = g_deferred_index.size(), dr.count = u, dr.start = g_deferred_vertices;
                dr.out = size_t(dst - gpu::raw_base());
                g_deferred_index.insert(g_deferred_index.end(), unique.begin(), unique.begin() + u);
                g_deferred.push_back(dr);
                g_deferred_vertices += u;
            }
            timing.shade += int64_t(os::now_ns() - t_s);
            timing.gpu_vertices += u;
            if (indexed)
                for (size_t k = 0; k < u; k++) slot[uq[k]] = -1;
        } else {
        full.resize(u), mesh.resize(u);
        MeshJob job;
        job.loader = &loader, job.map = &map, job.unique = &unique[0], job.full = &full[0], job.mesh = &mesh[0];
        job.count = u;
        uint64_t t_s = os::now_ns();
        if (u >= 64) os::pool_run(pool(), mesh_lane, &job);
        else mesh_lane(0, 1, &job);
        timing.shade += int64_t(os::now_ns() - t_s);
        if (indexed)
            for (size_t k = 0; k < u; k++) slot[unique[k]] = -1;
        // montagem por indices, com a mesma regra do Assembler (tiras alternam o vertice trocado)
        tris.clear();
        if (strip) {
            uint32_t buf[2] = {0, 0};
            int next = 0;
            bool ready = false;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t v = map_index[i];
                if (ready) tris.push_back(buf[0]), tris.push_back(buf[1]), tris.push_back(v);
                buf[next] = v;
                ready |= next == 1;
                next = topology == 1 ? 1 - next : 1;
            }
        } else {
            uint32_t whole = n - n % 3;
            for (uint32_t i = 0; i < whole; i++) tris.push_back(map_index[i]);
            for (uint32_t i = whole; i < n; i++) assembler.push(full[map_index[i]]);  // sobra: segue para o proximo
        }
        if (!tris.empty()) gpu::add_mesh(&mesh[0], &full[0], uint32_t(u), &tris[0], uint32_t(tris.size() / 3));
        }
    } else if (n >= 512) {
        static std::vector<int32_t> slot;  // indice do vertice -> posicao em `unique`, ou -1
        static std::vector<uint32_t> unique;
        static std::vector<Vertex> shaded;
        unique.clear();
        for (uint32_t i = 0; i < n; i++) {
            uint32_t index = INDEX_AT(i);
            if (index >= slot.size()) slot.resize(index + 1, -1);
            if (slot[index] < 0) {
                slot[index] = int32_t(unique.size());
                unique.push_back(index);
            }
        }
        shaded.resize(unique.size());
        ShadeJob job;
        job.loader = &loader, job.map = &map, job.unique = &unique[0], job.shaded = &shaded[0];
        job.count = unique.size();
        uint64_t t_s = os::now_ns();
        os::pool_run(pool(), shade_lane, &job);
        timing.shade += int64_t(os::now_ns() - t_s);
        for (uint32_t i = 0; i < n; i++) assembler.push(shaded[size_t(slot[INDEX_AT(i)])]);
        for (size_t k = 0; k < unique.size(); k++) slot[unique[k]] = -1;
    } else {
        Vec4 attrs[16];
        memset(attrs, 0, sizeof(attrs));
        if (indexed)
            for (int e = 0; e < 256; e++) cache[e].index = ~0u;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t index = INDEX_AT(i);
            if (indexed) {
                CacheEntry &e = cache[index & 255];
                if (e.index != index) {
                    loader.read(index, attrs);
                    e.v = shade(attrs, map);
                    e.index = index;
                }
                assembler.push(e.v);
            } else {
                loader.read(index, attrs);
                assembler.push(shade(attrs, map));
            }
        }
    }
#undef INDEX_AT
    timing.vertices += int64_t(os::now_ns() - t0);
    timing.vertex_count += n;
    end_draw();
    diag::set("pica: comandos");
}

// modo imediato: atributos escritos um a um pelos registradores de atributo fixo
void write_fixed_attr(uint32_t value) {
    fixed_buffer[fixed_words++] = value;
    if (fixed_words < 3) return;
    fixed_words = 0;
    Vec4 v = unpack_f24x4(fixed_buffer);
    uint32_t index = regs[FIXED_ATTR_INDEX] & 0xF;
    if (index != 0xF) {
        fixed_attr[index] = v;
        return;
    }
    immediate[immediate_count++] = v;
    if (immediate_count > int(regs[VS_INPUT_LAST] & 0xF)) {
        immediate_count = 0;
        begin_draw();
        OutputMap map;
        current_flat = nullptr;
        assembler.push(shade(immediate, map));
        end_draw();
    }
}

// tratamento de cada escrita de registrador; devolve a lista para onde saltar (0/1) ou -1
int write(uint32_t id, uint32_t value, uint32_t mask) {
    if (id >= REG_COUNT) return -1;
    regs[id] = (regs[id] & ~mask) | (value & mask);
    value = regs[id];

    switch (id) {
    case DRAW_ARRAYS: draw(false); break;
    case DRAW_INDEXED: draw(true); break;
    case FIXED_ATTR_INDEX:
        fixed_words = 0;
        immediate_count = 0;
        break;
    case FIXED_ATTR_DATA:
    case FIXED_ATTR_DATA + 1:
    case FIXED_ATTR_DATA + 2: write_fixed_attr(value); break;
    case PRIMITIVE_CONFIG:
    case PRIMITIVE_RESTART: assembler.reset(); break;
    case CMDBUF_JUMP0: return 0;
    case CMDBUF_JUMP1: return 1;

    case VS_FLOAT_INDEX: float_words = 0; break;
    case VS_INT:
    case VS_INT + 1:
    case VS_INT + 2:
    case VS_INT + 3:
        for (int c = 0; c < 4; c++) vs.i[id - VS_INT][c] = uint8_t(value >> (8 * c));
        break;
    case VS_BOOL: vs.b = uint16_t(value); break;
    case VS_CODE_INDEX:
    case VS_SWIZZLE_INDEX: break;
    default:
        if (id >= VS_FLOAT_DATA && id < VS_FLOAT_DATA + 8) {
            write_float_uniform(value);
        } else if (id >= VS_CODE_DATA && id < VS_CODE_DATA + 8) {
            uint32_t &at = regs[VS_CODE_INDEX];
            if (vs.code[at & 4095] != value) vs_revision++;
            vs.code[at & 4095] = value;
            at = (at & ~0xFFFu) | ((at + 1) & 0xFFF);
        } else if (id >= LIGHTING_LUT_DATA && id < LIGHTING_LUT_DATA + 8) {
            // indice nos bits 0-7 e tabela nos bits 8-12 do registrador de indice, com autoincremento
            uint32_t &at = regs[LIGHTING_LUT_INDEX];
            uint32_t table = (at >> 8) & 0x1F;
            // Teste 13: a versao so sobe quando o valor muda (o jogo reescreve as mesmas tabelas a cada modelo)
            if (table < 24 && lighting_lut[table][at & 0xFF] != value)
                lighting_lut[table][at & 0xFF] = value, lighting_lut_version++, lut_dirty_tables |= 1u << table;
            at = (at & ~0xFFu) | ((at + 1) & 0xFF);
        } else if (id >= FOG_LUT_DATA && id < FOG_LUT_DATA + 8) {
            uint32_t &at = regs[FOG_LUT_INDEX];
            if (fog_lut[at & 127] != value) fog_lut[at & 127] = value, fog_lut_version++, lut_dirty_tables |= 1u << 24;
            at = (at & ~0x7Fu) | ((at + 1) & 0x7F);
        } else if (id >= VS_SWIZZLE_DATA && id < VS_SWIZZLE_DATA + 8) {
            uint32_t &at = regs[VS_SWIZZLE_INDEX];
            if (vs.swizzle[at & 127] != value) vs_revision++;
            vs.swizzle[at & 127] = value;
            at = (at & ~0x7Fu) | ((at + 1) & 0x7F);
        }
    }
    return -1;
}

// Teste 18: registradores que fazem algo alem de guardar o valor (desenho, saltos, envio de constantes, codigo e
// tabelas). Os outros so guardam: vao direto, sem passar pelo switch do write() (~2 milhoes de palavras/s no mapa)
struct SpecialRegs {
    uint8_t on[REG_COUNT];
    void mark(uint32_t first, uint32_t count) {
        for (uint32_t i = 0; i < count; i++) on[first + i] = 1;
    }
    SpecialRegs() {
        memset(on, 0, sizeof(on));
        mark(DRAW_ARRAYS, 1), mark(DRAW_INDEXED, 1), mark(FIXED_ATTR_INDEX, 1), mark(FIXED_ATTR_DATA, 3);
        mark(PRIMITIVE_CONFIG, 1), mark(PRIMITIVE_RESTART, 1), mark(CMDBUF_JUMP0, 1), mark(CMDBUF_JUMP1, 1);
        mark(VS_FLOAT_INDEX, 1), mark(VS_INT, 4), mark(VS_BOOL, 1);
        mark(VS_FLOAT_DATA, 8), mark(VS_CODE_DATA, 8), mark(LIGHTING_LUT_DATA, 8), mark(FOG_LUT_DATA, 8);
        mark(VS_SWIZZLE_DATA, 8);
    }
};
const SpecialRegs g_special;

uint32_t byte_mask(uint32_t nibble) {
    return (nibble & 1 ? 0xFFu : 0) | (nibble & 2 ? 0xFF00u : 0) | (nibble & 4 ? 0xFF0000u : 0) |
           (nibble & 8 ? 0xFF000000u : 0);
}

// Teste 18: rajada de palavras no mesmo registrador de dados (LUT de iluminacao, constantes do vertex shader), com a
// mascara inteira: laco proprio, sem passar pelo write() a cada palavra. O jogo reenvia as LUTs a cada modelo (no mapa,
// milhoes de palavras por segundo). Devolve false se a rajada nao e destes registradores (vai pelo caminho comum)
bool data_burst(uint32_t id, bool consecutive, uint32_t value, const uint8_t *w, uint32_t count) {
    uint32_t base;
    if (id >= LIGHTING_LUT_DATA && id < LIGHTING_LUT_DATA + 8) base = LIGHTING_LUT_DATA;
    else if (id >= VS_FLOAT_DATA && id < VS_FLOAT_DATA + 8) base = VS_FLOAT_DATA;
    else return false;
    // um registrador de dados aceita qualquer um dos 8 apelidos: escrita consecutiva dentro deles e a mesma rajada
    if (consecutive && id + count >= base + 8) return false;
    if (base == LIGHTING_LUT_DATA) {
        uint32_t at = regs[LIGHTING_LUT_INDEX], v = value;
        for (uint32_t i = 0;; i++) {
            uint32_t table = (at >> 8) & 0x1F;
            if (table < 24 && lighting_lut[table][at & 0xFF] != v)
                lighting_lut[table][at & 0xFF] = v, lighting_lut_version++, lut_dirty_tables |= 1u << table;
            at = (at & ~0xFFu) | ((at + 1) & 0xFF);
            if (i == count) break;
            v = le32(w + 4 * i);
        }
        regs[LIGHTING_LUT_INDEX] = at;
        regs[consecutive ? id + count : id] = v;
        timing.lut_words += 1 + count;
    } else {
        uint32_t v = value;
        for (uint32_t i = 0;; i++) {
            write_float_uniform(v);
            if (i == count) break;
            v = le32(w + 4 * i);
        }
        regs[consecutive ? id + count : id] = v;
        timing.float_words += 1 + count;
    }
    return true;
}

void process_command_list(uint32_t addr, uint32_t size, const uint8_t *copy) {
    for (int lists = 0; lists < 4096; lists++) {
        const uint8_t *p;
        if (copy) {
            p = copy, copy = nullptr;  // so o primeiro trecho foi copiado
        } else {
            if (!mem::is_committed(mem::page_down(addr))) {
                LOG("pica: lista de comandos em %08x nao mapeada", addr);
                return;
            }
            p = mem::ptr(addr);
        }
        const uint8_t *end = p + (size / 4) * 4;
        int jump = -1;
        while (p + 8 <= end && jump < 0) {
            uint32_t value = le32(p), header = le32(p + 4);
            p += 8;
            uint32_t id = header & 0xFFFF, mask = byte_mask((header >> 16) & 0xF);
            uint32_t extra = (header >> 20) & 0x7FF;
            bool consecutive = (header >> 31) != 0;
            timing.words += 1 + extra;
            uint32_t avail = uint32_t((end - p) / 4), burst = extra < avail ? extra : avail;
            if (mask == 0xFFFFFFFFu && data_burst(id, consecutive, value, p, burst)) {
                // a palavra do cabecalho e as extras foram tratadas juntas
            } else {
                if (id < REG_COUNT && !g_special.on[id]) regs[id] = (regs[id] & ~mask) | (value & mask);
                else jump = write(id, value, mask);
                for (uint32_t i = 0; i < extra && p + 4 * i < end && jump < 0; i++) {
                    if (consecutive) id++;
                    uint32_t v = le32(p + 4 * i);
                    if (id < REG_COUNT && !g_special.on[id]) regs[id] = (regs[id] & ~mask) | (v & mask);
                    else jump = write(id, v, mask);
                }
            }
            p += 4 * (extra + (extra & 1));
        }
        if (jump < 0) return;
        // os registradores de "salto" trocam para outra lista na memoria da GPU
        uint32_t target = to_virtual((regs[CMDBUF_ADDR0 + jump] & 0x0FFFFFFF) << 3);
        if (!target) {
            LOG("pica: salto de lista para %08x nao mapeado", regs[CMDBUF_ADDR0 + jump] << 3);
            return;
        }
        addr = target;
        size = (regs[CMDBUF_SIZE0 + jump] & 0x1FFFFF) << 3;
    }
}

}  // namespace

int gpu_lanes() { return os::pool_lanes(pool()); }
void run_lanes(void (*fn)(int, int, void *), void *arg) { os::pool_run(pool(), fn, arg); }

void add_transfer_time(int64_t ns) { timing.transfer += ns; }

void run_command_list(uint32_t addr, uint32_t size, const uint8_t *copy) {
    uint64_t t0 = os::now_ns();
    diag::set("pica: comandos");
#if !defined(_XBOX)
    // NSMB2_SLOW_LIST_MS: simula no PC uma GPU lenta como a do console por software (teste de travamentos)
    static const int slow = getenv("NSMB2_SLOW_LIST_MS") ? atoi(getenv("NSMB2_SLOW_LIST_MS")) : 0;
    if (slow > 0) os::sleep_ms(uint32_t(slow));
#endif
    process_command_list(addr, size, copy);
    uint64_t t1 = os::now_ns();
    diag::set("pica: fim da lista");
    flush_draws();  // a GPU acaba a lista quando tudo nela foi desenhado
    uint64_t t2 = os::now_ns();
    timing.commands += int64_t(t1 - t0);
    timing.raster += int64_t(t2 - t1);
    timing.lists++;
}

Timing take_timing() {
    Timing t = timing;
    memset(&timing, 0, sizeof(timing));
    return t;
}

}  // namespace pica
