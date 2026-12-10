// Gerador de HLSL do caminho de GPU (ver gpu_shader.h). Cada pixel shader e montado para uma configuracao do PICA:
// so as unidades de textura usadas, os estagios do TEV com fontes, operandos e combinadores fixos, iluminacao com o
// numero certo de luzes. A matematica e a do raster.cpp/lighting.cpp (e do pica.frag do Clockwork, MIT), com os
// valores de cor em 0..255 guardados em float.
#include "gpu_shader.h"

namespace pica {
namespace gpu {
namespace {

struct Out {
    std::string s;
    void line(const char *fmt, ...) {
        char buf[2048];
        va_list ap;
        va_start(ap, fmt);
        _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
        va_end(ap);
        buf[sizeof(buf) - 1] = 0;
        s += buf;
        s += '\n';
    }
};

// fonte do TEV -> expressao float4 (0..255)
const char *source(uint32_t id, int stage, char *tmp) {
    switch (id) {
    case 0x0: return "primary";
    case 0x1: return "fprim";
    case 0x2: return "fsec";
    case 0x3: return "tex0";
    case 0x4: return "tex1";
    case 0x5: return "tex2";
    case 0xD: return "buf";
    case 0xE:
        _snprintf(tmp, 16, "c%d", PC_TEV_CONST + stage);
        return tmp;
    case 0xF: return "prev";
    default: return "zero";
    }
}

std::string color_operand(uint32_t src, uint32_t op, int stage) {
    char tmp[16];
    std::string s = source(src, stage, tmp);
    switch (op) {
    case 1: return "(255.0 - " + s + ".rgb)";
    case 2: return s + ".aaa";
    case 3: return "(255.0 - " + s + ".aaa)";
    case 4: return s + ".rrr";
    case 5: return "(255.0 - " + s + ".rrr)";
    case 8: return s + ".ggg";
    case 9: return "(255.0 - " + s + ".ggg)";
    case 12: return s + ".bbb";
    case 13: return "(255.0 - " + s + ".bbb)";
    default: return s + ".rgb";
    }
}

std::string alpha_operand(uint32_t src, uint32_t op, int stage) {
    char tmp[16];
    std::string s = source(src, stage, tmp);
    switch (op & 7) {
    case 0: return s + ".a";
    case 1: return "(255.0 - " + s + ".a)";
    case 2: return s + ".r";
    case 3: return "(255.0 - " + s + ".r)";
    case 4: return s + ".g";
    case 5: return "(255.0 - " + s + ".g)";
    case 6: return s + ".b";
    default: return "(255.0 - " + s + ".b)";
    }
}

// combinador; `t` e o tipo (float3 ou float)
std::string combine(uint32_t op, const char *t, const std::string &a, const std::string &b, const std::string &c) {
    switch (op) {
    case 1: return std::string("d255(") + a + " * " + b + ")";
    case 2: return std::string("min(") + a + " + " + b + ", 255.0)";
    case 3: return std::string("clamp(") + a + " + " + b + " - 128.0, 0.0, 255.0)";
    case 4: return std::string("d255(") + a + " * " + c + " + " + b + " * (255.0 - " + c + "))";
    case 5: return std::string("max(") + a + " - " + b + ", 0.0)";
    case 8: return std::string("min(floor((") + a + " * " + b + " + 255.0 * " + c + " + 0.5) / 255.0), 255.0)";
    case 9: return std::string("d255(min(") + a + " + " + b + ", 255.0) * " + c + ")";
    default: (void)t; return a;
    }
}

const char *COMMON =
    "float4 u8(float4 c) { return floor(saturate(c) * 255.0 + 0.5); }\n"
    "float3 d255(float3 x) { return floor((x + 1.0 + floor(x * (1.0 / 256.0))) * (1.0 / 256.0)); }\n"
    "float d255(float x) { return floor((x + 1.0 + floor(x * (1.0 / 256.0))) * (1.0 / 256.0)); }\n"
    "float3 td256(float3 x) { return sign(x) * floor(abs(x) * (1.0 / 256.0)); }\n"
    "float dot3(float3 a, float3 b) { float3 p = td256((a * 2.0 - 255.0) * (b * 2.0 - 255.0) + 128.0);\n"
    "    return clamp(p.x + p.y + p.z, 0.0, 255.0); }\n"
    "float2 lut_entry(float row, float index) {\n"
    "    return tex2Dlod(luts, float4((index + 0.5) / 256.0, (row + 0.5) / 25.0, 0, 0)).rg; }\n"
    "float lut(float row, float index, float delta) { float2 e = lut_entry(row, index); return e.x + e.y * delta; }\n"
    "float3 rotate(float4 q, float3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }\n";

const char *ALPHA_TEST[8] = {"false", "true", "prev.a == ref", "prev.a != ref",
                             "prev.a < ref", "prev.a <= ref", "prev.a > ref", "prev.a >= ref"};

void lighting(Out &o, const ShaderKey &k) {
    o.line("    float4 q = i.quat;");
    o.line("    float ql = length(q);");
    o.line("    if (ql > 0.0) q /= ql;");
    o.line("    float3 view = i.view.xyz;");
    o.line("    float3 nview = normalize(view);");
    o.line("    float4 shadow = float4(1, 1, 1, 1);");
    static const char *TEX[4] = {"tex0", "tex1", "tex2", "zero"};
    if (k.shadow) {
        o.line("    shadow = %s / 255.0;", TEX[k.shadow_selector & 3]);
        if (k.shadow_invert) o.line("    shadow = 1.0 - shadow;");
    }
    o.line("    float3 snormal = float3(0, 0, 1), stangent = float3(1, 0, 0);");
    if (k.bump_mode == 1 || k.bump_mode == 2) {
        o.line("    float3 bp = %s.rgb / 127.5 - 1.0;", TEX[k.bump_selector & 3]);
        if (k.bump_mode == 1) {
            if (k.bump_renorm) o.line("    bp.z = sqrt(max(1.0 - dot(bp.xy, bp.xy), 0.0));");
            o.line("    snormal = bp;");
        } else {
            o.line("    stangent = bp;");
        }
    }
    o.line("    float3 normal = rotate(q, snormal), tangent = rotate(q, stangent);");
    o.line("    float3 dsum = float3(0, 0, 0), ssum = float3(0, 0, 0);");
    o.line("    float dalpha = 1.0, salpha = 1.0;");
    static const int TABLE[7] = {0, 1, 8, 3, 6, 5, 4};
    for (int li = 0; li < k.light_count; li++) {
        const ShaderKey::Light &L = k.light[li];
        int c = PC_LIGHTS + 7 * li;
        o.line("    {");
        o.line(L.directional ? "        float3 lv = c%d.xyz;" : "        float3 lv = c%d.xyz + view;", c + 4);
        o.line("        float len = length(lv);");
        o.line("        lv = len > 0.0 ? lv / len : lv;");
        o.line("        float3 halfv = nview + lv;");
        o.line("        float datt = 1.0;");
        if (L.dist) {
            o.line("        float loc = saturate(c%d.y * len + c%d.x);", c + 6, c + 6);
            o.line("        float di = clamp(floor(loc * 256.0), 0.0, 255.0);");
            o.line("        datt = lut(%d.0, di, loc * 256.0 - di);", 16 + L.num);
        }
        for (int u = 0; u < 7; u++) {
            const ShaderKey::Lut &U = k.lut[u];
            o.line("        float lv%d = 1.0;", u);
            if (!U.enabled) continue;
            o.line("        {");
            switch (U.input) {
            case 0: o.line("            float x = dot(normal, normalize(halfv));"); break;
            case 1: o.line("            float x = dot(nview, normalize(halfv));"); break;
            case 2: o.line("            float x = dot(normal, nview);"); break;
            case 3: o.line("            float x = dot(lv, normal);"); break;
            case 4: o.line("            float x = dot(lv, c%d.xyz);", c + 5); break;
            case 5:
                if (k.light_config == 8) {
                    o.line("            float3 hn = normalize(halfv);");
                    o.line("            float x = dot(hn - normal * dot(normal, hn), tangent);");
                } else {
                    o.line("            float x = 0.0;");
                }
                break;
            default: o.line("            float x = 0.0;");
            }
            if (U.abs) {
                o.line("            x = %s;", L.two_sided ? "abs(x)" : "max(x, 0.0)");
                o.line("            float ix = clamp(floor(x * 256.0), 0.0, 255.0);");
                o.line("            float dx = x * 256.0 - ix;");
            } else {
                o.line("            float sx = clamp(floor(x * 128.0), -128.0, 127.0);");
                o.line("            float dx = x * 128.0 - sx;");
                o.line("            float ix = sx < 0.0 ? sx + 256.0 : sx;");
            }
            int table = u == 2 ? 8 + L.num : TABLE[u];
            o.line("            lv%d = c%d.x * lut(%d.0, ix, dx);", u, PC_LUT_SCALE + u, table);
            o.line("        }");
        }
        o.line("        float satt = %s;", L.spot ? "lv2" : "1.0");
        o.line("        float3 spec0 = c%d.rgb * lv0;", c + 0);
        o.line("        float3 refl = float3(lv4, %s, %s);", k.lut[5].enabled ? "lv5" : "lv4", k.lut[6].enabled ? "lv6" : "lv4");
        o.line("        float3 spec1 = refl * c%d.rgb * lv1;", c + 1);
        if (li == k.light_count - 1 && k.lut[3].enabled) {
            if (k.primary_alpha) o.line("        dalpha = lv3;");
            if (k.secondary_alpha) o.line("        salpha = lv3;");
        }
        o.line("        float nl = dot(lv, normal);");
        o.line("        nl = %s;", L.two_sided ? "abs(nl)" : "max(nl, 0.0)");
        o.line("        float clh = %s;", k.clamp_highlights ? "(nl == 0.0 ? 0.0 : 1.0)" : "1.0");
        if (L.geo0 || L.geo1) {
            o.line("        float g = dot(halfv, halfv);");
            o.line("        g = g == 0.0 ? 0.0 : min(nl / g, 1.0);");
            if (L.geo0) o.line("        spec0 *= g;");
            if (L.geo1) o.line("        spec1 *= g;");
        }
        o.line("        float3 sp = %s;", k.shadow_primary && L.shadowed ? "shadow.rgb" : "float3(1, 1, 1)");
        o.line("        float3 ss = %s;", k.shadow_secondary && L.shadowed ? "shadow.rgb" : "float3(1, 1, 1)");
        o.line("        dsum += (c%d.rgb * nl * sp + c%d.rgb) * (datt * satt);", c + 2, c + 3);
        o.line("        ssum += (spec0 + spec1) * ss * (clh * datt * satt);");
        o.line("    }");
    }
    if (k.shadow_alpha) {
        if (k.primary_alpha) o.line("    dalpha *= shadow.a;");
        if (k.secondary_alpha) o.line("    salpha *= shadow.a;");
    }
    o.line("    dsum += c%d.rgb;", PC_AMBIENT);
    o.line("    fprim = floor(saturate(float4(dsum, dalpha)) * 255.0);");
    o.line("    fsec = floor(saturate(float4(ssum, salpha)) * 255.0);");
}

}  // namespace

const char *vertex_shader() {
    return "struct I { float4 p : POSITION; float4 color : COLOR0; float4 tc01 : TEXCOORD0; float4 tc2w : TEXCOORD1;\n"
           "           float4 quat : TEXCOORD2; float4 view : TEXCOORD3; };\n"
           "struct O { float4 p : POSITION; float4 color : TEXCOORD0; float4 tc01 : TEXCOORD1; float4 tc2w : TEXCOORD2;\n"
           "           float4 quat : TEXCOORD3; float4 view : TEXCOORD4; };\n"
           "float4 half_pixel : register(c100);\n"
           "O main(I i) { O o; o.p = i.p + float4(half_pixel.xy * i.p.w, 0, 0); o.color = i.color; o.tc01 = i.tc01;\n"
           "    o.tc2w = i.tc2w; o.quat = i.quat; o.view = i.view; return o; }\n";
}

std::string pixel_shader(const ShaderKey &k) {
    Out o;
    o.s = "sampler s0 : register(s0);\nsampler s1 : register(s1);\nsampler s2 : register(s2);\n"
          "sampler luts : register(s3);\n";
    for (int c = 0; c < PC_COUNT; c++) {
        char buf[48];
        _snprintf(buf, sizeof(buf), "float4 c%d : register(c%d);\n", c, c);
        o.s += buf;
    }
    o.s += COMMON;
    o.line("struct I { float4 color : TEXCOORD0; float4 tc01 : TEXCOORD1; float4 tc2w : TEXCOORD2;");
    o.line("           float4 quat : TEXCOORD3; float4 view : TEXCOORD4; };");
    o.line("float4 main(I i, out float depth_out : DEPTH) : COLOR0 {");
    o.line("    float4 zero = float4(0, 0, 0, 0);");
    o.line("    float4 primary = u8(i.color);");
    // profundidade linear na tela (view.w = d*w, tc2w.w = w); W-buffer: d*w
    o.line("    float depth = saturate(%s);", k.wbuffer ? "i.view.w" : "i.view.w / i.tc2w.w");
    o.line("    depth_out = depth;");
    // texturas: v = 0 e a linha de baixo do PICA; as imagens ficam na ordem da memoria (linha 0 = v 1)
    static const char *UV[3] = {"uv0", "i.tc01.zw", "uv2"};
    o.line("    float2 uv0 = i.tc01.xy;");
    if (k.tex0_projected) o.line("    if (i.tc2w.z != 0.0) uv0 /= i.tc2w.z;");
    o.line("    float2 uv2 = %s;", k.tex2_uses_tex1 ? "i.tc01.zw" : "i.tc2w.xy");
    for (int u = 0; u < 3; u++) {
        if (!k.sample[u]) {
            o.line("    float4 tex%d = zero;", u);
            continue;
        }
        o.line("    float4 tex%d = u8(tex2D(s%d, float2(%s.x, 1.0 - %s.y)));", u, u, UV[u], UV[u]);
        if (k.border[u][0] || k.border[u][1]) {
            std::string cond;
            if (k.border[u][0]) cond += std::string("(") + UV[u] + ".x < 0.0 || " + UV[u] + ".x > 1.0)";
            if (k.border[u][1]) {
                if (!cond.empty()) cond += " || ";
                cond += std::string("(") + UV[u] + ".y < 0.0 || " + UV[u] + ".y > 1.0)";
            }
            o.line("    if (%s) tex%d = c%d;", cond.c_str(), u, PC_BORDER + u);
        }
    }
    o.line("    float4 fprim = zero, fsec = zero;");
    if (k.lighting) lighting(o, k);
    o.line("    float4 buf = c%d, nbuf = c%d, prev = zero;", PC_BUFFER_INIT, PC_BUFFER_INIT);
    for (int s = 0; s < k.tev_count; s++) {
        const ShaderKey::Stage &st = k.tev[s];
        o.line("    {");
        o.line("        float3 ca = %s, cb = %s, cc = %s;", color_operand(st.csrc[0], st.cop[0], s).c_str(),
               color_operand(st.csrc[1], st.cop[1], s).c_str(), color_operand(st.csrc[2], st.cop[2], s).c_str());
        o.line("        float aa = %s, ab = %s, ac = %s;", alpha_operand(st.asrc[0], st.aop[0], s).c_str(),
               alpha_operand(st.asrc[1], st.aop[1], s).c_str(), alpha_operand(st.asrc[2], st.aop[2], s).c_str());
        float cs = float(1 << st.cscale), as = float(1 << st.ascale);
        if (st.ccomb == 6 || st.ccomb == 7) {
            o.line("        float d = min(dot3(ca, cb) * %.1f, 255.0);", cs);
            o.line("        float3 rc = float3(d, d, d);");
        } else {
            o.line("        float3 rc = min(%s * %.1f, 255.0);", combine(st.ccomb, "float3", "ca", "cb", "cc").c_str(), cs);
        }
        if (st.ccomb == 7) o.line("        float ra = rc.r;");
        else o.line("        float ra = min(%s * %.1f, 255.0);", combine(st.acomb, "float", "aa", "ab", "ac").c_str(), as);
        o.line("        prev = float4(rc, ra);");
        o.line("        buf = nbuf;");  // a fonte "buffer" anda um estagio atras da atualizacao
        if (st.update_color) o.line("        nbuf.rgb = prev.rgb;");
        if (st.update_alpha) o.line("        nbuf.a = prev.a;");
        o.line("    }");
    }
    if (k.fog) {
        o.line("    {");
        o.line("        float index = %s * 128.0;", k.fog_flip ? "(1.0 - depth)" : "depth");
        o.line("        float fi = clamp(floor(index), 0.0, 127.0);");
        o.line("        float f = saturate(lut(24.0, fi, index - fi));");
        o.line("        prev.rgb = floor(f * prev.rgb + (1.0 - f) * c%d.rgb);", PC_FOG_COLOR);
        o.line("    }");
    }
    if (k.alpha_test) {
        o.line("    float ref = c%d.x;", PC_ALPHA_REF);
        o.line("    if (!(%s)) clip(-1);", ALPHA_TEST[k.alpha_func & 7]);
    }
    o.line("    return prev / 255.0;");
    o.line("}");
    return o.s;
}

}  // namespace gpu
}  // namespace pica
