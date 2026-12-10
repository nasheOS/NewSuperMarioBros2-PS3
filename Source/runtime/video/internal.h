#pragma once
// Estado compartilhado da implementacao do PICA200 (processador de comandos, shaders, rasterizador). Portado de
// runtime/src/video/internal.h do Clockwork (MIT, (c) 2026 watchmakerers), so o caminho de software, sem as
// extensoes de tela larga e sem o renderizador de GPU do SDL.
#include "color.h"

namespace pica {

// indices dos registradores (palavras de 32 bits), nomes do 3dbrew (GPU/Internal Registers)
enum Reg {
    CULL_MODE = 0x040,
    VIEWPORT_WIDTH = 0x041,  // f24, metade da largura
    VIEWPORT_HEIGHT = 0x043,
    DEPTH_SCALE = 0x04D,  // f24
    DEPTH_OFFSET = 0x04E,
    VS_OUTPUT_COUNT = 0x04F,
    VS_OUTPUT_MAP = 0x050,  // 7 registradores, um byte de semantica por componente
    SCISSOR_MODE = 0x065,
    SCISSOR_MIN = 0x066,
    SCISSOR_MAX = 0x067,
    VIEWPORT_XY = 0x068,
    DEPTHMAP_ENABLE = 0x06D,

    TEX_CONFIG = 0x080,
    TEX0_BORDER = 0x081,  // unidade 0; as unidades 1 e 2 comecam em 0x091 e 0x099
    TEX0_DIM = 0x082,
    TEX0_PARAM = 0x083,
    TEX0_ADDR = 0x085,
    TEX0_FORMAT = 0x08E,

    TEV_BUFFER_CONFIG = 0x0E0,  // tambem o modo da neblina (bits 0-2) e a inversao (bit 16)
    FOG_COLOR = 0x0E1,
    FOG_LUT_INDEX = 0x0E6,
    FOG_LUT_DATA = 0x0E8,  // 8 registradores
    TEV_BUFFER_COLOR = 0x0FD,

    COLOR_OP = 0x100,
    BLEND_FUNC = 0x101,
    LOGIC_OP = 0x102,
    BLEND_COLOR = 0x103,
    ALPHA_TEST = 0x104,
    STENCIL_TEST = 0x105,
    STENCIL_OP = 0x106,
    DEPTH_COLOR_MASK = 0x107,
    COLOR_WRITE_ALLOW = 0x113,
    DEPTH_STENCIL_READ_ALLOW = 0x114,
    DEPTH_STENCIL_WRITE_ALLOW = 0x115,
    DEPTH_FORMAT = 0x116,
    COLOR_FORMAT = 0x117,
    DEPTH_ADDR = 0x11C,
    COLOR_ADDR = 0x11D,
    FB_DIM = 0x11E,

    LIGHT0 = 0x140,  // 8 luzes de 0x10 registradores
    LIGHTING_AMBIENT = 0x1C0,
    LIGHTING_NUM_LIGHTS = 0x1C2,
    LIGHTING_CONFIG0 = 0x1C3,
    LIGHTING_CONFIG1 = 0x1C4,
    LIGHTING_LUT_INDEX = 0x1C5,
    LIGHTING_OFF = 0x1C6,  // bit 0 = iluminacao por fragmento desligada
    LIGHTING_LUT_DATA = 0x1C8,  // 8 registradores
    LIGHTING_LUT_ABS = 0x1D0,
    LIGHTING_LUT_INPUT = 0x1D1,
    LIGHTING_LUT_SCALE = 0x1D2,
    LIGHTING_PERMUTATION = 0x1D9,

    ATTR_BASE = 0x200,
    ATTR_FORMAT_LO = 0x201,
    ATTR_FORMAT_HI = 0x202,
    ATTR_LOADER = 0x203,  // 12 carregadores de 3 registradores
    INDEX_BUFFER = 0x227,
    VERTEX_COUNT = 0x228,
    VERTEX_OFFSET = 0x22A,
    DRAW_ARRAYS = 0x22E,
    DRAW_INDEXED = 0x22F,
    FIXED_ATTR_INDEX = 0x232,
    FIXED_ATTR_DATA = 0x233,  // 3 registradores
    CMDBUF_SIZE0 = 0x238,
    CMDBUF_ADDR0 = 0x23A,
    CMDBUF_JUMP0 = 0x23C,
    CMDBUF_JUMP1 = 0x23D,
    VS_INPUT_LAST = 0x242,
    PRIMITIVE_CONFIG = 0x25E,
    PRIMITIVE_RESTART = 0x25F,

    VS_BOOL = 0x2B0,
    VS_INT = 0x2B1,  // 4 registradores
    VS_INPUT_CONFIG = 0x2B9,
    VS_ENTRY = 0x2BA,
    VS_INPUT_MAP_LO = 0x2BB,
    VS_INPUT_MAP_HI = 0x2BC,
    VS_OUTPUT_MASK = 0x2BD,
    VS_FLOAT_INDEX = 0x2C0,
    VS_FLOAT_DATA = 0x2C1,  // 8 registradores
    VS_CODE_INDEX = 0x2CB,
    VS_CODE_DATA = 0x2CC,  // 8 registradores
    VS_SWIZZLE_INDEX = 0x2D5,
    VS_SWIZZLE_DATA = 0x2D6,  // 8 registradores

    REG_COUNT = 0x300
};

extern uint32_t regs[REG_COUNT];

// tabelas enviadas por registradores: 24 LUTs de iluminacao de 256 entradas (valor de 12 bits, diferenca de 12 bits
// com sinal para a proxima) e a LUT de neblina de 128 entradas
extern uint32_t lighting_lut[24][256];
extern uint32_t lighting_lut_version;  // muda a cada escrita numa LUT de iluminacao
extern uint32_t fog_lut[128];
extern uint32_t fog_lut_version;   // Teste 13: muda quando um valor da neblina muda
extern uint32_t lut_dirty_tables;  // bits 0-23 iluminacao, 24 neblina: tabelas mudadas desde o ultimo retrato

// float de 24 bits: sinal, expoente de 7 bits (vies 63), mantissa de 16; sem infinitos nem NaN
inline float f24(uint32_t v) {
    if ((v & 0x7FFFFF) == 0) return (v & 0x800000) ? -0.0f : 0.0f;
    return bits_float(((v & 0x800000) << 8) | ((((v >> 16) & 0x7F) + 64) << 23) | ((v & 0xFFFF) << 7));
}

struct Vec4 {
    float v[4];
    float &operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};
inline Vec4 vec4(float x, float y, float z, float w) {
    Vec4 r;
    r.v[0] = x, r.v[1] = y, r.v[2] = z, r.v[3] = w;
    return r;
}

// atributos do vertice depois do vertex shader, pela semantica de saida
enum Semantic {
    POS = 0,     // x y z w
    QUAT = 4,    // x y z w
    COLOR = 8,   // r g b a
    TEX0 = 12,   // u v
    TEX1 = 14,   // u v
    TEX0_W = 16,
    VIEW = 18,   // x y z
    TEX2 = 22,   // u v
    SEMANTIC_COUNT = 24
};
struct Vertex {
    float a[SEMANTIC_COUNT];
};

// programa e uniformes do vertex shader
struct ShaderSetup {
    uint32_t code[4096];
    uint32_t swizzle[128];
    Vec4 f[96];
    uint8_t i[4][4];  // repeticoes do laco, aL inicial, incremento, sem uso
    uint16_t b;
};
extern ShaderSetup vs;

// roda o vertex shader a partir de `entry` com as entradas v0-v15, gravando o0-o15
void run_shader(const ShaderSetup &s, uint32_t entry, const Vec4 in[16], Vec4 out[16]);
// programa achatado (shader_flat.cpp); nulo = fica no interpretador. `revision` muda quando o codigo muda
struct FlatProgram;
extern uint32_t vs_revision;
const FlatProgram *flat_program(const ShaderSetup &s, uint32_t entry, uint32_t revision);
void run_flat(const FlatProgram *p, const ShaderSetup &s, const Vec4 in[16], Vec4 out[16]);
// muda a cada escrita de uniforme float (retrato das constantes do vertex shader na GPU)
extern uint32_t vs_float_version;
// entradas do shader e o mapa de saida (registrador, canal) -> semantica; comparado byte a byte (zerar antes)
struct VsLayout {
    uint8_t input_count, component_count;
    uint8_t input_registers[16];
    uint8_t comp[28][3];  // registrador, canal, semantica
    uint16_t fixed_inputs;  // entradas sem array (valor fixo do desenho): vem de constantes, nao do fluxo de vertices
};
// Etapa 5: o programa achatado em HLSL vs_3_0 (vazio = nao da; fica na CPU). Entradas: um float4 por atributo com
// array em TEXCOORD0-15 (na ordem); as fixas em c99-c114 (pela posicao da entrada); constantes c0-c95 do PICA,
// c96 = 1, c97/c98 = viewport e profundidade; saidas iguais as do vertex_shader() do caminho de GPU
std::string flat_hlsl(const FlatProgram *p, const VsLayout &l);
uint32_t flat_serial(const FlatProgram *p);  // identidade do programa (os ponteiros sao reaproveitados)

// configuracao de uma unidade de textura, fixada no inicio do desenho
struct Texture {
    const uint8_t *data;  // nulo quando desligada ou fora da memoria da GPU
    uint32_t addr, bytes;  // endereco fisico e tamanho dos texels
    uint32_t width, height, format, wrap_s, wrap_t;
    bool mag_linear, min_linear;
    Rgba border;
    Texture()
        : data(nullptr), addr(0), bytes(0), width(0), height(0), format(0), wrap_s(0), wrap_t(0), mag_linear(false),
          min_linear(false) {
        border = rgba(0, 0, 0, 0);
    }
};
Texture load_texture(int unit);
// amostra em coordenadas normalizadas (v = 0 e a linha de baixo, como no PICA)
Rgba sample_texture(const Texture &t, float u, float v);

// transferencia entre buffers do host (dimensoes como no comando GX; saida antes da reducao)
void convert_transfer(const uint8_t *src, uint32_t in_w, uint32_t in_h, uint8_t *dst, uint32_t out_w, uint32_t out_h,
                      uint32_t flags);

// iluminacao por fragmento: um retrato dos registradores e LUTs, tirado por desenho (e reaproveitado enquanto
// nao mudam), para os desenhos enfileirados manterem a iluminacao com que foram emitidos
// Definidos aqui (antes solo en lighting.cpp) para que el tipo este completo donde
// se usa std::shared_ptr<const LightingState> (raster.cpp): con SNC, borrar un tipo
// incompleto en el shim de shared_ptr no llamaria al destructor.
struct Vec3 {
    float x, y, z;
    Vec3 operator+(const Vec3 &o) const { return v3(x + o.x, y + o.y, z + o.z); }
    Vec3 operator-(const Vec3 &o) const { return v3(x - o.x, y - o.y, z - o.z); }
    Vec3 operator*(float s) const { return v3(x * s, y * s, z * s); }
    Vec3 operator*(const Vec3 &o) const { return v3(x * o.x, y * o.y, z * o.z); }
    static Vec3 v3(float a, float b, float c) {
        Vec3 r;
        r.x = a, r.y = b, r.z = c;
        return r;
    }
};
inline Vec3 v3(float a, float b, float c) { return Vec3::v3(a, b, c); }
inline float dot(const Vec3 &a, const Vec3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3 &a, const Vec3 &b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline Vec3 normalized(const Vec3 &v) {
    float l = sqrtf(dot(v, v));
    return l > 0 ? v * (1.0f / l) : v;
}
struct Light {
    Vec3 specular0, specular1, diffuse, ambient, position, spot;
    bool directional, two_sided, geo0, geo1;
    float dist_bias, dist_scale;
    int num;
};
struct LutUse {
    bool enabled, abs;
    uint32_t input;
    float scale;
};
struct LightingState {
    int count;
    Light lights[8];
    Vec3 ambient;
    uint32_t config;
    bool shadow, shadow_invert, shadow_primary, shadow_secondary, shadow_alpha;
    bool primary_alpha, secondary_alpha, clamp_highlights, bump_renorm;
    uint32_t shadow_selector, bump_selector, bump_mode;
    uint32_t disable_shadow, disable_spot, disable_dist;
    LutUse d0, d1, fr, rr, rg, rb, sp;
    uint32_t luts[24][256];
};
std::shared_ptr<const LightingState> latch_lighting();
// calcula as cores primaria (difusa) e secundaria (especular) do fragmento a partir do quaternion da normal e do
// vetor de visao interpolados; `tex` tem as unidades 0-3
void fragment_lighting(const LightingState &ls, const float quat[4], const float view[3], const Rgba tex[4],
                       Rgba &primary, Rgba &secondary);

// recorta, rasteriza e sombreia um triangulo (vertices no espaco de recorte) no alvo atual
void draw_triangle(const Vertex &v0, const Vertex &v1, const Vertex &v2);
// no inicio de um desenho: fixa o estado (alvo, texturas, TEV)
void begin_draw();
// enfileira os triangulos juntados desde begin_draw
void end_draw();
// rasteriza os desenhos enfileirados (em paralelo); chamado no fim de cada lista de comandos
void flush_draws();
// Teste 13: decodifica os atributos adiados dos desenhos do lote (antes de o lote ir para a thread do D3D)
void run_deferred_raw();

// threads de trabalho da GPU (sombreamento de vertices e rasterizacao)
int gpu_lanes();
void run_lanes(void (*fn)(int lane, int lanes, void *arg), void *arg);
void add_transfer_time(int64_t ns);

}  // namespace pica
