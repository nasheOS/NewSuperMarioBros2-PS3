// Interpretador do vertex shader do PICA200. Portado de runtime/src/video/shader.cpp do Clockwork (MIT, (c) 2026
// watchmakerers); e a referencia que o NSMB2 Recompiled usa para conferir o seu JIT (NSMB2_VERIFY_VERTEX).
// Semantica do hardware (3dbrew, Citra): 0 * inf = 0, MIN/MAX escolhem o segundo operando com NaN, LOOP soma a aL
// um byte sem sinal. Sem memoria do convidado aqui: nada muda entre little e big-endian.
#include "internal.h"
#include "../core/log.h"

namespace pica {
namespace {

// 0 * qualquer coisa e 0 no PICA, inclusive 0 * inf
inline float mul(float a, float b) {
    float r = a * b;
    if (is_nan(r) && !is_nan(a) && !is_nan(b)) r = 0.0f;
    return r;
}

inline bool compare(float a, float b, uint32_t op) {
    switch (op) {
    case 0: return a == b;
    case 1: return a != b;
    case 2: return a < b;
    case 3: return a <= b;
    case 4: return a > b;
    case 5: return a >= b;
    default: return true;
    }
}

struct Frame {
    uint32_t final_pc, return_pc, loop_pc;
    uint8_t repeat, increment;
    bool loop;
};
inline Frame frame(uint32_t final_pc, uint32_t return_pc, uint32_t loop_pc, uint8_t repeat, uint8_t increment,
                   bool loop) {
    Frame f;
    f.final_pc = final_pc, f.return_pc = return_pc, f.loop_pc = loop_pc;
    f.repeat = repeat, f.increment = increment, f.loop = loop;
    return f;
}

inline Vec4 swizzle(const Vec4 &v, uint32_t selector, bool negate) {
    Vec4 r;
    for (int i = 0; i < 4; i++) {
        float x = v[(selector >> (2 * (3 - i))) & 3];
        r[i] = negate ? -x : x;
    }
    return r;
}

struct Machine {
    const ShaderSetup &s;
    const Vec4 *in;
    Vec4 tmp[16];
    int32_t addr[3];  // a0.x, a0.y, aL
    bool cond[2];
    Frame stack[16];
    int sp;
    Vec4 ones;

    Machine(const ShaderSetup &setup, const Vec4 *input) : s(setup), in(input), sp(0) {
        memset(tmp, 0, sizeof(tmp));
        addr[0] = addr[1] = addr[2] = 0;
        cond[0] = cond[1] = false;
        ones = vec4(1, 1, 1, 1);
    }

    const Vec4 &source(uint32_t reg, int32_t offset) const {
        if (reg < 0x10) return in[reg];
        if (reg < 0x20) return tmp[reg - 0x10];
        int32_t index = int32_t(reg - 0x20) + offset;
        return index >= 0 && index < 96 ? s.f[index] : ones;
    }
    bool evaluate(uint32_t ins) const {
        bool x = ((ins >> 25) & 1) == uint32_t(cond[0]), y = ((ins >> 24) & 1) == uint32_t(cond[1]);
        switch ((ins >> 22) & 3) {
        case 0: return x || y;
        case 1: return x && y;
        case 2: return x;
        default: return y;
        }
    }
    void push(const Frame &f) {
        if (sp < 16) stack[sp++] = f;
    }
};

bool warned_opcode = false, warned_end = false;

}  // namespace

void run_shader(const ShaderSetup &s, uint32_t entry, const Vec4 in[16], Vec4 out[16]) {
    Machine m(s, in);
    uint32_t pc = entry;

    for (int steps = 0; steps < 0x40000; steps++) {
        while (m.sp > 0 && pc == m.stack[m.sp - 1].final_pc) {
            Frame &f = m.stack[m.sp - 1];
            if (f.loop) {
                m.addr[2] += f.increment;
                if (f.repeat-- == 0) {
                    pc = f.return_pc;
                    m.sp--;
                } else {
                    pc = f.loop_pc;
                }
            } else {
                pc = f.return_pc;
                m.sp--;
            }
        }
        uint32_t ins = s.code[pc & 4095];
        uint32_t op = ins >> 26;

        // aritmetica: operandos, swizzles e mascara de destino vem do descritor
        if (op < 0x20 || op >= 0x2E) {
            uint32_t s1, s2, s3 = 0, dest, desc;
            int32_t off1 = 0, off2 = 0, off3 = 0;
            if (op >= 0x30) {  // MAD / MADI
                desc = s.swizzle[ins & 0x1F];
                uint32_t idx = (ins >> 22) & 3;
                int32_t a = idx ? m.addr[idx - 1] : 0;
                dest = (ins >> 24) & 0x1F;
                s1 = (ins >> 17) & 0x1F;
                if (op >= 0x38) {
                    s2 = (ins >> 10) & 0x7F, s3 = (ins >> 5) & 0x1F, off2 = a;
                } else {
                    s2 = (ins >> 12) & 0x1F, s3 = (ins >> 5) & 0x7F, off3 = a;
                }
            } else {
                desc = s.swizzle[ins & 0x7F];
                uint32_t idx = (ins >> 19) & 3;
                int32_t a = idx ? m.addr[idx - 1] : 0;
                dest = (ins >> 21) & 0x1F;
                if (op >= 0x18 && op <= 0x1B) {  // formas invertidas: o operando largo e o src2
                    s1 = (ins >> 14) & 0x1F, s2 = (ins >> 7) & 0x7F, off2 = a;
                } else {
                    s1 = (ins >> 12) & 0x7F, s2 = (ins >> 7) & 0x1F, off1 = a;
                }
            }
            Vec4 a = swizzle(m.source(s1, off1), (desc >> 5) & 0xFF, ((desc >> 4) & 1) != 0);
            Vec4 b = swizzle(m.source(s2, off2), (desc >> 14) & 0xFF, ((desc >> 13) & 1) != 0);
            uint32_t mask = desc & 0xF;
            Vec4 r = a;

            switch (op) {
            case 0x00:  // ADD
                for (int i = 0; i < 4; i++) r[i] = a[i] + b[i];
                break;
            case 0x01: {  // DP3
                float d = mul(a[0], b[0]) + mul(a[1], b[1]) + mul(a[2], b[2]);
                r = vec4(d, d, d, d);
                break;
            }
            case 0x02: {  // DP4
                float d = mul(a[0], b[0]) + mul(a[1], b[1]) + mul(a[2], b[2]) + mul(a[3], b[3]);
                r = vec4(d, d, d, d);
                break;
            }
            case 0x03:    // DPH
            case 0x18: {  // DPHI
                float d = mul(a[0], b[0]) + mul(a[1], b[1]) + mul(a[2], b[2]) + b[3];
                r = vec4(d, d, d, d);
                break;
            }
            case 0x04:  // DST
            case 0x19:  // DSTI
                r = vec4(1.0f, mul(a[1], b[1]), a[2], b[3]);
                break;
            case 0x05: {  // EX2
                float d = exp2_(a[0]);
                r = vec4(d, d, d, d);
                break;
            }
            case 0x06: {  // LG2
                float d = log2_(a[0]);
                r = vec4(d, d, d, d);
                break;
            }
            case 0x07:  // LITP: prende as entradas de um calculo de potencia de iluminacao
                r = vec4(fmaxf_(a[0], 0.0f), fminf_(fmaxf_(a[1], -127.9961f), 127.9961f), 0.0f, fmaxf_(a[3], 0.0f));
                m.cond[0] = a[0] >= 0.0f, m.cond[1] = a[3] >= 0.0f;
                break;
            case 0x08:  // MUL
                for (int i = 0; i < 4; i++) r[i] = mul(a[i], b[i]);
                break;
            case 0x09:  // SGE
            case 0x1A:  // SGEI
                for (int i = 0; i < 4; i++) r[i] = a[i] >= b[i] ? 1.0f : 0.0f;
                break;
            case 0x0A:  // SLT
            case 0x1B:  // SLTI
                for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? 1.0f : 0.0f;
                break;
            case 0x0B:  // FLR
                for (int i = 0; i < 4; i++) r[i] = floorf(a[i]);
                break;
            case 0x0C:  // MAX
                for (int i = 0; i < 4; i++) r[i] = a[i] > b[i] ? a[i] : b[i];
                break;
            case 0x0D:  // MIN
                for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? a[i] : b[i];
                break;
            case 0x0E: {  // RCP
                float d = 1.0f / a[0];
                r = vec4(d, d, d, d);
                break;
            }
            case 0x0F: {  // RSQ
                float d = 1.0f / sqrtf(a[0]);
                r = vec4(d, d, d, d);
                break;
            }
            case 0x12:  // MOVA
                if (mask & 8) m.addr[0] = int32_t(a[0]);
                if (mask & 4) m.addr[1] = int32_t(a[1]);
                mask = 0;
                break;
            case 0x13:  // MOV
                break;
            case 0x2E:
            case 0x2F:  // CMP
                m.cond[0] = compare(a[0], b[0], (ins >> 24) & 7);
                m.cond[1] = compare(a[1], b[1], (ins >> 21) & 7);
                mask = 0;
                break;
            default:
                if (op >= 0x30) {  // MAD / MADI
                    Vec4 c = swizzle(m.source(s3, off3), (desc >> 23) & 0xFF, ((desc >> 22) & 1) != 0);
                    for (int i = 0; i < 4; i++) r[i] = mul(a[i], b[i]) + c[i];
                } else {
                    if (!warned_opcode) LOG("pica: opcode de shader desconhecido %#x em %#x", op, pc);
                    warned_opcode = true;
                    mask = 0;
                }
            }
            if (mask) {
                Vec4 &d = dest < 0x10 ? out[dest] : m.tmp[dest - 0x10];
                for (int i = 0; i < 4; i++)
                    if (mask & (8 >> i)) d[i] = r[i];
            }
            pc++;
            continue;
        }

        // controle de fluxo
        uint32_t num = ins & 0xFF, dst = (ins >> 10) & 0xFFF;
        switch (op) {
        case 0x22:  // END
            return;
        case 0x20:  // BREAK
        case 0x23:  // BREAKC
            if (op == 0x20 || m.evaluate(ins)) {
                int k = m.sp - 1;
                while (k >= 0 && !m.stack[k].loop) k--;
                if (k >= 0) {
                    pc = m.stack[k].return_pc;
                    m.sp = k;
                    continue;
                }
            }
            break;
        case 0x24:  // CALL
        case 0x25:  // CALLC
        case 0x26:  // CALLU
            if (op == 0x24 || (op == 0x25 && m.evaluate(ins)) || (op == 0x26 && ((s.b >> ((ins >> 22) & 0xF)) & 1))) {
                m.push(frame(dst + num, pc + 1, 0, 0, 0, false));
                pc = dst;
                continue;
            }
            break;
        case 0x27:    // IFU
        case 0x28: {  // IFC
            bool taken = op == 0x27 ? ((s.b >> ((ins >> 22) & 0xF)) & 1) != 0 : m.evaluate(ins);
            if (taken) {
                m.push(frame(dst, dst + num, 0, 0, 0, false));
                pc++;
            } else {
                m.push(frame(dst + num, dst + num, 0, 0, 0, false));
                pc = dst;
            }
            continue;
        }
        case 0x29: {  // LOOP: corpo pc+1..dst inclusive, i.x + 1 vezes
            const uint8_t *iu = s.i[(ins >> 22) & 3];
            m.addr[2] = iu[1];
            m.push(frame(dst + 1, dst + 1, pc + 1, iu[0], iu[2], true));
            pc++;
            continue;
        }
        case 0x2C:  // JMPC
            if (m.evaluate(ins)) {
                pc = dst;
                continue;
            }
            break;
        case 0x2D:  // JMPU: salta quando o uniforme booleano difere do bit 0 de NUM
            if (((s.b >> ((ins >> 22) & 0xF)) & 1) == uint32_t(!(num & 1))) {
                pc = dst;
                continue;
            }
            break;
        default:  // NOP, EMIT, SETEMIT (so geometry shaders)
            break;
        }
        pc++;
    }
    if (!warned_end) LOG("pica: vertex shader em %#x nao chegou ao END", entry);
    warned_end = true;
}

}  // namespace pica
