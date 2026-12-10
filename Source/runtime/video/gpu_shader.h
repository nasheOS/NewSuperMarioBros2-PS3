#pragma once
// Gerador dos shaders HLSL (vs_3_0 / ps_3_0) que fazem na GPU do Xbox 360 (e no D3D9 do PC de verificacao) o trabalho
// por pixel do PICA200: unidades de textura, TEV de seis estagios, iluminacao por fragmento, neblina, teste de alfa e a
// profundidade presa em [0,1]. Documentation\ETAPA4_GPU_XENOS.md, secao 2.
//
// O ps_3_0 nao tem inteiros nem operacoes de bits (o pica.frag do Clockwork, MIT, usa os dois): cada configuracao vira
// um shader proprio, com a matematica de 8 bits do hardware em float (inteiros ate 65025 sao exatos em fp32) e as
// escolhas do TEV fixas no codigo, como o gerador de shaders do Citra. Mesma matematica do raster.cpp/lighting.cpp.
#include "internal.h"

namespace pica {
namespace gpu {

// tudo o que muda o codigo do pixel shader; comparado byte a byte (zerar antes de preencher)
struct ShaderKey {
    struct Stage {
        uint8_t csrc[3], cop[3], asrc[3], aop[3];
        uint8_t ccomb, acomb, cscale, ascale, update_color, update_alpha;
    } tev[6];
    uint8_t tev_count;
    uint8_t sample[3];     // unidade amostrada
    uint8_t border[3][2];  // cor de borda em s/t (modo 1)
    uint8_t tex2_uses_tex1, tex0_projected;
    uint8_t alpha_test, alpha_func;
    uint8_t fog, fog_flip, wbuffer;
    // iluminacao por fragmento (zerada quando desligada)
    uint8_t lighting, light_count, light_config;
    uint8_t shadow, shadow_invert, shadow_primary, shadow_secondary, shadow_alpha, shadow_selector;
    uint8_t primary_alpha, secondary_alpha, clamp_highlights, bump_mode, bump_selector, bump_renorm;
    struct Lut {
        uint8_t enabled, abs, input;
    } lut[7];  // d0, d1, sp, fr, rr, rg, rb
    struct Light {
        uint8_t num, directional, two_sided, geo0, geo1, dist, spot, shadowed;
    } light[8];
    uint8_t pad[2];
};

// registradores de constantes do pixel shader
enum {
    PC_TEV_CONST = 0,     // c0-c5: cor constante de cada estagio (0-255)
    PC_BUFFER_INIT = 6,   // c6
    PC_FOG_COLOR = 7,     // c7 (0-255)
    PC_BORDER = 8,        // c8-c10 (0-255)
    PC_ALPHA_REF = 11,    // c11.x
    PC_AMBIENT = 12,      // c12 (0-1)
    PC_LUT_SCALE = 13,    // c13.x..c19.x: escala das LUTs d0 d1 sp fr rr rg rb
    PC_LIGHTS = 20,       // c20 + 7 * luz: especular0, especular1, difusa, ambiente, posicao, holofote, (vies, escala)
    PC_COUNT = 76
};

// a textura das LUTs: 256 x 25, R = valor, G = diferenca para a proxima; linhas 0-23 iluminacao, 24 neblina
const int LUT_ROWS = 25;

std::string pixel_shader(const ShaderKey &k);
const char *vertex_shader();

}  // namespace gpu
}  // namespace pica
