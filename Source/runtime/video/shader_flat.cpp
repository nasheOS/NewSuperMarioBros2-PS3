// Vertex shader do PICA "achatado": o equivalente, sem gerar codigo executavel (o Xbox 360 nao permite), ao JIT do
// NSMB2 Recompiled (src/pica_shader_jit.cpp, MIT, Okxmir), que decide uma vez por estado do desenho tudo o que e
// uniforme. Aqui o programa vira uma lista linear de micro-operacoes ja decodificadas: CALL/CALLU/IFU/JMPU embutidos,
// LOOP com contagem uniforme desenrolado (aL vira constante), swizzles, sinais e registradores resolvidos uma vez.
// IFC, CALLC e JMPC para a frente viram saltos condicionais; JMPC para tras e BREAKC continuam no interpretador.
// Mesma semantica do interpretador: 0 * qualquer coisa = 0, MIN/MAX escolhem o segundo com NaN.
// Perfil do NSMB2 (2026-12-06, NSMB2_DUMP_VS): mais de 95% dos vertices em dois programas so com CALL.
#include "internal.h"
#include <algorithm>
#include "../core/log.h"

namespace pica {

struct FlatSrc {
    uint8_t file;   // 0 entrada, 1 temporario, 2 constante, 3 "uns" (constante fora da faixa)
    uint8_t rel;    // 0 nenhum, 1 a0.x, 2 a0.y (aL ja resolvido na compilacao)
    uint16_t index;
    uint8_t sw[4];
    uint8_t neg;
};
struct FlatOp {
    uint8_t op, mask, dest_out, dest;
    FlatSrc s[3];
    uint32_t cond;    // IF: a instrucao original (bits de condicao); CMP: os dois comparadores
    uint32_t target;  // IF (quando falso) e JMP: indice da micro-operacao de destino
};
const uint8_t OP_IF = 0x40, OP_JMP = 0x41, OP_END = 0x42, OP_JMPC = 0x43;  // JMPC: salta quando a condicao vale
struct FlatProgram {
    std::vector<FlatOp> ops;
    uint32_t serial;
};

namespace {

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

inline float fmul(float a, float b) {
    float r = a * b;
    if (r != r && a == a && b == b) r = 0.0f;  // 0 * inf = 0 no PICA
    return r;
}

FlatSrc make_src(uint32_t reg, uint32_t rel, int32_t aL, uint32_t selector, bool negate) {
    FlatSrc s;
    memset(&s, 0, sizeof(s));
    for (int i = 0; i < 4; i++) s.sw[i] = uint8_t((selector >> (2 * (3 - i))) & 3);
    s.neg = negate;
    if (reg < 0x10) {
        s.file = 0, s.index = uint16_t(reg);
    } else if (reg < 0x20) {
        s.file = 1, s.index = uint16_t(reg - 0x10);
    } else {
        int32_t index = int32_t(reg - 0x20);
        if (rel == 3) index += aL, rel = 0;  // aL e conhecido em cada volta desenrolada
        if (rel == 0 && (index < 0 || index >= 96)) {
            s.file = 3;
        } else {
            s.file = 2, s.index = uint16_t(index), s.rel = uint8_t(rel);
        }
    }
    return s;
}

// decodifica uma instrucao aritmetica como o interpretador e devolve a micro-operacao
FlatOp decode(const ShaderSetup &s, uint32_t ins, int32_t aL) {
    uint32_t op = ins >> 26;
    uint32_t s1, s2, s3 = 0, dest, desc;
    uint32_t r1 = 0, r2 = 0, r3 = 0;
    if (op >= 0x30) {
        desc = s.swizzle[ins & 0x1F];
        uint32_t idx = (ins >> 22) & 3;
        dest = (ins >> 24) & 0x1F;
        s1 = (ins >> 17) & 0x1F;
        if (op >= 0x38) s2 = (ins >> 10) & 0x7F, s3 = (ins >> 5) & 0x1F, r2 = idx;
        else s2 = (ins >> 12) & 0x1F, s3 = (ins >> 5) & 0x7F, r3 = idx;
    } else {
        desc = s.swizzle[ins & 0x7F];
        uint32_t idx = (ins >> 19) & 3;
        dest = (ins >> 21) & 0x1F;
        if (op >= 0x18 && op <= 0x1B) s1 = (ins >> 14) & 0x1F, s2 = (ins >> 7) & 0x7F, r2 = idx;
        else s1 = (ins >> 12) & 0x7F, s2 = (ins >> 7) & 0x1F, r1 = idx;
    }
    FlatOp f;
    memset(&f, 0, sizeof(f));
    f.op = uint8_t(op >= 0x30 ? 0x30 : op);
    f.mask = uint8_t(desc & 0xF);
    f.dest_out = dest < 0x10;
    f.dest = uint8_t(dest < 0x10 ? dest : dest - 0x10);
    f.s[0] = make_src(s1, r1, aL, (desc >> 5) & 0xFF, ((desc >> 4) & 1) != 0);
    f.s[1] = make_src(s2, r2, aL, (desc >> 14) & 0xFF, ((desc >> 13) & 1) != 0);
    if (op >= 0x30) f.s[2] = make_src(s3, r3, aL, (desc >> 23) & 0xFF, ((desc >> 22) & 1) != 0);
    return f;
}

// emissor recursivo: uma regiao [pc, stop) do programa vira micro-operacoes; CALL, IFU, CALLU, JMPU e LOOP uniformes
// sao resolvidos aqui; IFC e CALLC viram saltos condicionais; JMPC e BREAKC fazem desistir (interpretador)
struct Emitter {
    const ShaderSetup &s;
    FlatProgram *p;
    uint32_t entry;
    int depth, steps;
    bool failed, ended;
    Emitter(const ShaderSetup &setup, FlatProgram *prog, uint32_t e)
        : s(setup), p(prog), entry(e), depth(0), steps(0), failed(false), ended(false), next_id(0) {}

    void fail(const char *why, uint32_t pc, uint32_t op) {
        static int told = 0;
        if (!failed && told++ < 16) {
            LOG("pica: entrada %#x fica no interpretador: %s (op %#x em %#x)", entry, why, op, pc);
#if !defined(_XBOX)
            // NSMB2_DUMP_FLOW: as instrucoes de fluxo do programa (para entender o desvio que nao foi achatado)
            if (getenv("NSMB2_DUMP_FLOW") && told <= 2)
                for (uint32_t a = 0; a < 4096; a++) {
                    uint32_t ins = s.code[a], o = ins >> 26;
                    if (o >= 0x20 && o < 0x2E && o != 0x21 && o != 0x2A && o != 0x2B)
                        LOG("  fluxo %03x: op %#x dst %03x num %02x cond %x/%x/%u b%u", a, o, (ins >> 10) & 0xFFF,
                            ins & 0xFF, (ins >> 25) & 1, (ins >> 24) & 1, (ins >> 22) & 3, (ins >> 22) & 0xF);
                }
#endif
        }
        failed = true;
    }
    uint32_t emit_branch(uint8_t kind, uint32_t cond) {
        FlatOp f;
        memset(&f, 0, sizeof(f));
        f.op = kind, f.cond = cond;
        p->ops.push_back(f);
        return uint32_t(p->ops.size() - 1);
    }
    void patch(uint32_t at) { p->ops[at].target = uint32_t(p->ops.size()); }

    // tipo da regiao: o que acontece quando o fluxo chega ao fim dela (stop)
    enum Kind { R_MAIN, R_CALL, R_THEN, R_ELSE, R_LOOP, R_SKIP };
    static bool exit_is_stop(int kind) { return kind == R_CALL || kind == R_ELSE || kind == R_SKIP; }

    // salto para um endereco fora da regiao atual (JMPU de dentro de um bloco pulado, por exemplo): fica pendente ate
    // uma regiao da cadeia que o criou chegar ao endereco (nunca uma copia irma: outra chamada, outra volta do laco)
    struct Pending {
        uint32_t target, at;
        std::vector<uint32_t> chain;
    };
    std::vector<Pending> pending;
    std::vector<uint32_t> stack;
    uint32_t next_id;

    void resolve_at(uint32_t pc, uint32_t id) {
        for (size_t i = 0; i < pending.size();) {
            const Pending &q = pending[i];
            if (q.target == pc && std::find(q.chain.begin(), q.chain.end(), id) != q.chain.end()) {
                p->ops[q.at].target = uint32_t(p->ops.size());
                pending.erase(pending.begin() + i);
            } else {
                i++;
            }
        }
    }

    void region(uint32_t pc, uint32_t stop, int32_t aL, int kind = R_MAIN) {
        if (++depth > 32) {
            fail("aninhamento demais", pc, 0);
            return;
        }
        uint32_t id = next_id++, start = pc;
        stack.push_back(id);
        while (!failed && !ended && pc != stop) {
            if (stop != 0xFFFFFFFFu && pc > stop) {  // um bloco pulou por cima do fim: salto para dentro de outro bloco
                fail("salto para dentro de um bloco", pc, 0);
                break;
            }
            if (++steps > 0x40000 || p->ops.size() > 16384) {
                fail("programa grande demais", pc, 0);
                break;
            }
            if (!pending.empty()) resolve_at(pc, id);
            uint32_t ins = s.code[pc & 4095], op = ins >> 26;
            if (op < 0x20 || op >= 0x2E) {
                FlatOp f = decode(s, ins, aL);
                if (op == 0x2E || op == 0x2F) f.cond = ins;  // CMP: guarda os comparadores
                if (op == 0x07) f.cond = 1;                  // LITP: atualiza as flags
                p->ops.push_back(f);
                pc++;
                continue;
            }
            uint32_t num = ins & 0xFF, dst = (ins >> 10) & 0xFFF;
            bool ub = ((s.b >> ((ins >> 22) & 0xF)) & 1) != 0;
            switch (op) {
            case 0x22:  // END
                emit_branch(OP_END, 0);
                ended = true;
                break;
            case 0x24:  // CALL
                region(dst, dst + num, aL, R_CALL);
                ended = false;  // um END dentro da sub-rotina ja foi emitido; o resto segue (caminho que nao o atingiu)
                pc++;
                break;
            case 0x26:  // CALLU
                if (ub) region(dst, dst + num, aL, R_CALL), ended = false;
                pc++;
                break;
            case 0x25: {  // CALLC
                uint32_t at = emit_branch(OP_IF, ins);
                region(dst, dst + num, aL, R_CALL);
                ended = false;
                patch(at);
                pc++;
                break;
            }
            case 0x27:  // IFU
                if (ub) region(pc + 1, dst, aL, R_THEN);
                else region(dst, dst + num, aL, R_ELSE);
                ended = false;
                pc = dst + num;
                break;
            case 0x28: {  // IFC: se a condicao vale, pc+1..dst-1; senao dst..dst+num-1; os dois seguem em dst+num
                uint32_t at = emit_branch(OP_IF, ins);
                region(pc + 1, dst, aL, R_THEN);
                ended = false;
                uint32_t jump = emit_branch(OP_JMP, 0);
                patch(at);
                region(dst, dst + num, aL, R_ELSE);
                ended = false;
                patch(jump);
                pc = dst + num;
                break;
            }
            case 0x29: {  // LOOP: corpo pc+1..dst, i.x + 1 vezes, aL comecando em i.y e somando i.z
                const uint8_t *iu = s.i[(ins >> 22) & 3];
                int32_t l = iu[1];
                for (int k = 0; k <= iu[0] && !failed; k++, l += iu[2]) {
                    region(pc + 1, dst + 1, l, R_LOOP);
                    ended = false;
                }
                pc = dst + 1;
                break;
            }
            case 0x2D:  // JMPU
                if ((ub ? 1u : 0u) != uint32_t(!(num & 1))) {
                    pc++;
                } else if (dst > pc && dst < stop) {
                    pc = dst;
                } else if (dst == stop && exit_is_stop(kind)) {
                    pc = dst;  // fim da regiao: o fluxo segue como no fim normal dela
                } else if (dst > stop) {
                    Pending q;
                    q.target = dst, q.at = emit_branch(OP_JMP, 0), q.chain = stack;
                    pending.push_back(q);
                    ended = true;  // o resto desta regiao nao e alcancado por este caminho
                } else {
                    fail("JMPU para tras ou para dentro de um bloco", pc, op);
                }
                break;
            case 0x20:  // BREAK
            case 0x23:  // BREAKC
                fail("BREAK", pc, op);
                break;
            case 0x2C: {  // JMPC para a frente: o trecho pulado vira um bloco condicional que segue em dst
                if (!(dst > pc && (dst < stop || (dst == stop && exit_is_stop(kind))))) {
                    fail(dst <= pc ? "JMPC para tras (laco)" : "JMPC para fora do bloco", pc, op);
                    break;
                }
                uint32_t at = emit_branch(OP_JMPC, ins);
                region(pc + 1, dst, aL, R_SKIP);
                ended = false;
                patch(at);
                pc = dst;
                break;
            }
            default:  // NOP, EMIT, SETEMIT
                pc++;
            }
        }
        // salto pendente para dentro desta regiao que nao foi alcancado: o fluxo nao e o que o achatador entende
        for (size_t i = 0; i < pending.size() && !failed; i++)
            if (pending[i].target >= start && pending[i].target < stop &&
                std::find(pending[i].chain.begin(), pending[i].chain.end(), id) != pending[i].chain.end())
                fail("salto pendente nao resolvido", pending[i].target, 0);
        stack.pop_back();
        depth--;
    }
};

FlatProgram *flatten(const ShaderSetup &s, uint32_t entry) {
    static uint32_t next_serial = 0;
    FlatProgram *p = new FlatProgram;
    p->serial = ++next_serial;
    Emitter e(s, p, entry);
    e.region(entry, 0xFFFFFFFFu, 0);
    if (!e.failed && !e.pending.empty()) e.fail("salto pendente nao resolvido", e.pending[0].target, 0);
    if (e.failed) {
        delete p;
        return nullptr;
    }
    FlatOp f;
    memset(&f, 0, sizeof(f));
    f.op = OP_END;
    p->ops.push_back(f);
    return p;
}

struct CacheKey {
    uint32_t revision, entry, b;
    uint8_t i[16];
    bool operator<(const CacheKey &o) const { return memcmp(this, &o, sizeof(*this)) < 0; }
};
std::map<CacheKey, FlatProgram *> cache;

}  // namespace

const FlatProgram *flat_program(const ShaderSetup &s, uint32_t entry, uint32_t revision) {
    // a chave e o conteudo do programa (o jogo reenvia o mesmo codigo com frequencia): hash so quando muda
    static uint32_t hashed_revision = 0xFFFFFFFFu, code_hash = 0;
    if (revision != hashed_revision) {
        uint32_t h = 2166136261u;
        for (int i = 0; i < 4096; i++) h = (h ^ s.code[i]) * 16777619u;
        for (int i = 0; i < 128; i++) h = (h ^ s.swizzle[i]) * 16777619u;
        code_hash = h, hashed_revision = revision;
    }
    CacheKey k;
    memset(&k, 0, sizeof(k));
    k.revision = code_hash, k.entry = entry, k.b = s.b;
    memcpy(k.i, s.i, 16);
    std::map<CacheKey, FlatProgram *>::iterator it = cache.find(k);
    if (it != cache.end()) return it->second;
    if (cache.size() >= 256) {  // limite: recomeca (os programas sao baratos de achatar)
        for (it = cache.begin(); it != cache.end(); ++it) delete it->second;
        cache.clear();
    }
    FlatProgram *p = flatten(s, entry);
    static int told = 0;
    if (told++ < 64)
        LOG("pica: programa de vertice %#x %s (%u micro-operacoes)", entry, p ? "achatado" : "fica no interpretador",
            p ? unsigned(p->ops.size()) : 0);
    cache[k] = p;
    return p;
}

void run_flat(const FlatProgram *p, const ShaderSetup &s, const Vec4 in[16], Vec4 out[16]) {
    Vec4 tmp[16];
    memset(tmp, 0, sizeof(tmp));
    static const float ones[4] = {1, 1, 1, 1};
    int32_t a0[2] = {0, 0};
    bool cond[2] = {false, false};
    const FlatOp *first = p->ops.empty() ? nullptr : &p->ops[0], *op = first, *end = first + p->ops.size();
    for (; op < end; op++) {
        if (op->op >= OP_IF) {
            if (op->op == OP_END) return;
            if (op->op == OP_JMP) {
                op = first + op->target - 1;
                continue;
            }
            uint32_t ins = op->cond;  // IF/CALLC/JMPC: avalia como o interpretador
            bool x = ((ins >> 25) & 1) == uint32_t(cond[0]), y = ((ins >> 24) & 1) == uint32_t(cond[1]);
            uint32_t mode = (ins >> 22) & 3;
            bool taken = mode == 0 ? (x || y) : mode == 1 ? (x && y) : mode == 2 ? x : y;
            if (op->op == OP_JMPC ? taken : !taken) op = first + op->target - 1;
            continue;
        }
        float v[3][4];
        int nsrc = op->op == 0x30 ? 3 : 2;
        for (int k = 0; k < nsrc; k++) {
            const FlatSrc &src = op->s[k];
            const float *base;
            switch (src.file) {
            case 0: base = in[src.index].v; break;
            case 1: base = tmp[src.index].v; break;
            case 2: {
                int32_t i = int32_t(src.index) + (src.rel ? a0[src.rel - 1] : 0);
                base = i >= 0 && i < 96 ? s.f[i].v : ones;
                break;
            }
            default: base = ones;
            }
            if (src.neg) {
                v[k][0] = -base[src.sw[0]], v[k][1] = -base[src.sw[1]], v[k][2] = -base[src.sw[2]], v[k][3] = -base[src.sw[3]];
            } else {
                v[k][0] = base[src.sw[0]], v[k][1] = base[src.sw[1]], v[k][2] = base[src.sw[2]], v[k][3] = base[src.sw[3]];
            }
        }
        const float *a = v[0], *b = v[1];
        float r[4] = {a[0], a[1], a[2], a[3]};
        uint32_t mask = op->mask;
        switch (op->op) {
        case 0x00:
            for (int i = 0; i < 4; i++) r[i] = a[i] + b[i];
            break;
        case 0x01: {
            float d = fmul(a[0], b[0]) + fmul(a[1], b[1]) + fmul(a[2], b[2]);
            r[0] = r[1] = r[2] = r[3] = d;
            break;
        }
        case 0x02: {
            float d = fmul(a[0], b[0]) + fmul(a[1], b[1]) + fmul(a[2], b[2]) + fmul(a[3], b[3]);
            r[0] = r[1] = r[2] = r[3] = d;
            break;
        }
        case 0x03:
        case 0x18: {
            float d = fmul(a[0], b[0]) + fmul(a[1], b[1]) + fmul(a[2], b[2]) + b[3];
            r[0] = r[1] = r[2] = r[3] = d;
            break;
        }
        case 0x04:
        case 0x19:
            r[0] = 1.0f, r[1] = fmul(a[1], b[1]), r[2] = a[2], r[3] = b[3];
            break;
        case 0x05: r[0] = r[1] = r[2] = r[3] = exp2_(a[0]); break;
        case 0x06: r[0] = r[1] = r[2] = r[3] = log2_(a[0]); break;
        case 0x07:
            r[0] = fmaxf_(a[0], 0.0f), r[1] = fminf_(fmaxf_(a[1], -127.9961f), 127.9961f), r[2] = 0.0f;
            r[3] = fmaxf_(a[3], 0.0f);
            cond[0] = a[0] >= 0.0f, cond[1] = a[3] >= 0.0f;
            break;
        case 0x08:
            for (int i = 0; i < 4; i++) r[i] = fmul(a[i], b[i]);
            break;
        case 0x09:
        case 0x1A:
            for (int i = 0; i < 4; i++) r[i] = a[i] >= b[i] ? 1.0f : 0.0f;
            break;
        case 0x0A:
        case 0x1B:
            for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? 1.0f : 0.0f;
            break;
        case 0x0B:
            for (int i = 0; i < 4; i++) r[i] = floorf(a[i]);
            break;
        case 0x0C:
            for (int i = 0; i < 4; i++) r[i] = a[i] > b[i] ? a[i] : b[i];
            break;
        case 0x0D:
            for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? a[i] : b[i];
            break;
        case 0x0E: r[0] = r[1] = r[2] = r[3] = 1.0f / a[0]; break;
        case 0x0F: r[0] = r[1] = r[2] = r[3] = 1.0f / sqrtf(a[0]); break;
        case 0x12:
            if (mask & 8) a0[0] = int32_t(a[0]);
            if (mask & 4) a0[1] = int32_t(a[1]);
            mask = 0;
            break;
        case 0x13: break;
        case 0x2E:
        case 0x2F:  // CMP
            cond[0] = compare(a[0], b[0], (op->cond >> 24) & 7);
            cond[1] = compare(a[1], b[1], (op->cond >> 21) & 7);
            mask = 0;
            break;
        case 0x30: {
            const float *c = v[2];
            for (int i = 0; i < 4; i++) r[i] = fmul(a[i], b[i]) + c[i];
            break;
        }
        default: mask = 0;
        }
        if (mask) {
            float *d = op->dest_out ? out[op->dest].v : tmp[op->dest].v;
            if (mask & 8) d[0] = r[0];
            if (mask & 4) d[1] = r[1];
            if (mask & 2) d[2] = r[2];
            if (mask & 1) d[3] = r[3];
        }
    }
}

// ---- Etapa 5: o programa achatado em HLSL vs_3_0 ----
//
// Mesma lista de micro-operacoes do run_flat, uma instrucao HLSL por micro-operacao. Os saltos sao todos para a frente
// (o achatamento desiste dos outros): o programa vira blocos basicos, cada um executado se a "posicao atual" R ainda
// nao passou dele (um salto tomado leva R ao destino). Sem saltos, codigo corrido.

namespace {

const char XYZW[] = "xyzw";

void put(std::string &o, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    if (n < 0) n = int(strlen(buf));
    o.append(buf, size_t(n));
}

std::string hlsl_src(const FlatSrc &s) {
    std::string r = s.neg ? "-" : "";
    char base[48];
    switch (s.file) {
    case 0: _snprintf(base, sizeof(base), "v%u", s.index); break;
    case 1: _snprintf(base, sizeof(base), "t%u", s.index); break;
    case 2:
        if (s.rel) _snprintf(base, sizeof(base), "rel(%u.0 + a0.%c)", s.index, s.rel == 1 ? 'x' : 'y');
        else _snprintf(base, sizeof(base), "C[%u]", s.index);
        break;
    default: _snprintf(base, sizeof(base), "C[96]");
    }
    base[sizeof(base) - 1] = 0;
    r += base;
    r += '.';
    for (int i = 0; i < 4; i++) r += XYZW[s.sw[i] & 3];
    return r;
}

// condicao de IF/JMPC como o run_flat: x = (cx == bit 25), y = (cy == bit 24), modo nos bits 22-23
std::string hlsl_taken(uint32_t ins) {
    char x[24], y[24];
    _snprintf(x, sizeof(x), "(cx == %u.0)", (ins >> 25) & 1);
    _snprintf(y, sizeof(y), "(cy == %u.0)", (ins >> 24) & 1);
    x[sizeof(x) - 1] = y[sizeof(y) - 1] = 0;
    switch ((ins >> 22) & 3) {
    case 0: return std::string("(") + x + " || " + y + ")";
    case 1: return std::string("(") + x + " && " + y + ")";
    case 2: return x;
    default: return y;
    }
}

const char *hlsl_compare(uint32_t op) {
    static const char *const ops[6] = {"==", "!=", "<", "<=", ">", ">="};
    return op < 6 ? ops[op] : nullptr;
}

}  // namespace

uint32_t flat_serial(const FlatProgram *p) { return p ? p->serial : 0; }

namespace {

// uma micro-operacao aritmetica em HLSL (mesma semantica do run_flat)
void hlsl_op(std::string &o, const FlatOp &f, const char *ind) {
    int nsrc = f.op == 0x30 ? 3 : 2;
    put(o, "%ssa = %s; sb = %s;", ind, hlsl_src(f.s[0]).c_str(), hlsl_src(f.s[1]).c_str());
    if (nsrc == 3) put(o, " sc = %s;", hlsl_src(f.s[2]).c_str());
    o += ' ';
    uint32_t mask = f.mask;
    switch (f.op) {
    case 0x00: o += "res = sa + sb;"; break;
    case 0x01: o += "res = dot(sa.xyz, sb.xyz).xxxx;"; break;
    case 0x02: o += "res = dot(sa, sb).xxxx;"; break;
    case 0x03:
    case 0x18: o += "res = (dot(sa.xyz, sb.xyz) + sb.w).xxxx;"; break;
    case 0x04:
    case 0x19: o += "res = float4(1.0, sa.y * sb.y, sa.z, sb.w);"; break;
    case 0x05: o += "res = exp2(sa.x).xxxx;"; break;
    case 0x06: o += "res = log2(sa.x).xxxx;"; break;
    case 0x07:
        o += "res = float4(max(sa.x, 0.0), clamp(sa.y, -127.9961, 127.9961), 0.0, max(sa.w, 0.0)); "
             "cx = sa.x >= 0.0 ? 1.0 : 0.0; cy = sa.w >= 0.0 ? 1.0 : 0.0;";
        break;
    case 0x08: o += "res = sa * sb;"; break;
    case 0x09:
    case 0x1A: o += "res = (sa >= sb) ? 1.0 : 0.0;"; break;
    case 0x0A:
    case 0x1B: o += "res = (sa < sb) ? 1.0 : 0.0;"; break;
    case 0x0B: o += "res = floor(sa);"; break;
    case 0x0C: o += "res = (sa > sb) ? sa : sb;"; break;
    case 0x0D: o += "res = (sa < sb) ? sa : sb;"; break;
    case 0x0E: o += "res = (1.0 / sa.x).xxxx;"; break;
    case 0x0F: o += "res = rsqrt(sa.x).xxxx;"; break;
    case 0x12:
        if (mask & 8) o += "a0.x = tr(sa.x); ";
        if (mask & 4) o += "a0.y = tr(sa.y);";
        mask = 0;
        break;
    case 0x13: o += "res = sa;"; break;
    case 0x2E:
    case 0x2F: {
        const char *c1 = hlsl_compare((f.cond >> 24) & 7), *c2 = hlsl_compare((f.cond >> 21) & 7);
        if (c1) put(o, "cx = (sa.x %s sb.x) ? 1.0 : 0.0; ", c1);
        else o += "cx = 1.0; ";
        if (c2) put(o, "cy = (sa.y %s sb.y) ? 1.0 : 0.0;", c2);
        else o += "cy = 1.0;";
        mask = 0;
        break;
    }
    case 0x30: o += "res = sa * sb + sc;"; break;
    default: mask = 0;
    }
    if (mask) {
        char m[5];
        int c = 0;
        if (mask & 8) m[c++] = 'x';
        if (mask & 4) m[c++] = 'y';
        if (mask & 2) m[c++] = 'z';
        if (mask & 1) m[c++] = 'w';
        m[c] = 0;
        put(o, " %c%u.%s = res.%s;", f.dest_out ? 'q' : 't', f.dest, m, m);
    }
    o += '\n';
}

// volta do achatamento para codigo estruturado: os saltos sairam de IF/CALLC (salto quando falso para o fim do
// "entao", e um JMP no fim dele pulando o "senao"), de JMPC para a frente (pula um trecho) e de saidas para o END
// (viram return). Qualquer outro formato desiste (o desenho fica na CPU).
struct Structurer {
    const std::vector<FlatOp> &ops;
    size_t end_at;  // indice do END final
    std::string &o;
    bool failed;
    Structurer(const std::vector<FlatOp> &v, std::string &out) : ops(v), end_at(v.size() - 1), o(out), failed(false) {}

    bool is_end(uint32_t t) const { return t >= end_at || ops[t].op == OP_END; }
    void ind(int depth) { o.append(size_t(4 + 4 * depth), ' '); }

    void block(size_t a, size_t b, int depth) {
        if (depth > 24) {
            failed = true;
            return;
        }
        std::string pad(size_t(4 + 4 * depth), ' ');
        for (size_t k = a; k < b && !failed;) {
            const FlatOp &f = ops[k];
            if (f.op < OP_IF) {
                hlsl_op(o, f, pad.c_str());
                k++;
                continue;
            }
            if (f.op == OP_END) {
                o += pad + "return;\n";
                k++;
                continue;
            }
            uint32_t t = f.target;
            if (f.op == OP_JMP) {
                if (is_end(t)) o += pad + "return;\n";
                else if (!(t == b && k + 1 == b)) failed = true;  // salto para o fim do proprio trecho: nada
                k++;
                continue;
            }
            std::string cond = hlsl_taken(f.cond);
            if (f.op == OP_JMPC) {
                if (t <= b && t > k) {
                    const FlatOp &last = ops[t - 1];
                    o += pad + "[branch] if (!" + cond + ") {\n";
                    if (t - 1 > k && last.op == OP_JMP && last.target >= t && last.target <= b) {
                        // o trecho pulado acaba num JMP adiante: e um "senao" (JMPC do PICA sobre um bloco com saida)
                        size_t e = last.target;
                        block(k + 1, t - 1, depth + 1);
                        o += pad + "} else {\n";
                        block(t, e, depth + 1);
                        k = e;
                    } else {
                        block(k + 1, t, depth + 1);
                        k = t;
                    }
                    o += pad + "}\n";
                } else if (is_end(t)) {
                    o += pad + "if " + cond + " return;\n";
                    k++;
                } else {
                    failed = true;
                }
                continue;
            }
            // IF: salta para t quando falso
            if (t > k && t <= b) {
                const FlatOp &last = ops[t - 1];
                if (t - 1 > k && last.op == OP_JMP && last.target >= t && last.target <= b) {
                    size_t e = last.target;
                    o += pad + "[branch] if " + cond + " {\n";
                    block(k + 1, t - 1, depth + 1);
                    o += pad + "} else {\n";
                    block(t, e, depth + 1);
                    o += pad + "}\n";
                    k = e;
                } else {
                    o += pad + "[branch] if " + cond + " {\n";
                    block(k + 1, t, depth + 1);  // um JMP para o END no fim vira return
                    o += pad + "}\n";
                    k = t;
                }
            } else if (is_end(t)) {
                o += pad + "if (!" + cond + ") return;\n";
                k++;
            } else {
                failed = true;
            }
        }
    }
};

}  // namespace

std::string flat_hlsl(const FlatProgram *p, const VsLayout &l) {
    if (!p || p->ops.empty() || p->ops.back().op != OP_END) return std::string();
    std::string body;
    body.reserve(16384);
    Structurer st(p->ops, body);
    st.block(0, p->ops.size(), 0);
    if (st.failed) {
        static int told = 0;
        if (told++ < 16) LOG("pica: programa achatado com saltos fora do formato estruturado; vertex shader na CPU");
#if !defined(_XBOX)
        if (getenv("NSMB2_DUMP_HLSL") && told <= 4) {
            std::string list;
            for (size_t k = 0; k < p->ops.size(); k++)
                if (p->ops[k].op >= OP_IF) {
                    char b[40];
                    _snprintf(b, sizeof(b), " %u:%s->%u", unsigned(k),
                              p->ops[k].op == OP_IF ? "IF" : p->ops[k].op == OP_JMP ? "JMP" : p->ops[k].op == OP_JMPC ? "JMPC" : "END",
                              p->ops[k].target);
                    b[sizeof(b) - 1] = 0;
                    list += b;
                }
            LOG("pica: fluxo achatado (%u micro-operacoes):%s", unsigned(p->ops.size()), list.c_str());
        }
#endif
        return std::string();
    }
    std::string o;
    o.reserve(body.size() + 4096);
    o += "float4 C[97] : register(c0);\n"  // c96 = (1,1,1,1): constante fora da faixa
         "float4 K : register(c97);\n"     // tela: x*K.x + w*K.y, y*K.z + w*K.w (meio pixel incluido)
         "float4 Dz : register(c98);\n"    // profundidade*w = z*Dz.x + w*Dz.y
         "float4 rel(float i) { return C[(i >= 0.0 && i < 96.0) ? i : 96.0]; }\n"
         "float4 F[16] : register(c99);\n"  // entradas fixas do desenho
         "float tr(float x) { return x < 0.0 ? -floor(-x) : floor(x); }\n";
    for (int r = 0; r < 16; r++) put(o, "static float4 v%d, t%d, q%d;\n", r, r, r);
    o += "static float2 a0;\nstatic float cx, cy;\n"
         "void prog() {\n"
         "    float4 sa, sb, sc, res;\n";
    o += body;
    o += "}\n";
    o += "struct I {";
    uint32_t streamed = 0;
    for (uint32_t i = 0; i < l.input_count; i++)
        if (!((l.fixed_inputs >> i) & 1)) put(o, " float4 a%u : TEXCOORD%u;", i, streamed++);
    if (!streamed) return std::string();  // sem nenhum array: fica na CPU
    o += " };\n"
         "struct O { float4 p : POSITION; float4 color : TEXCOORD0; float4 tc01 : TEXCOORD1; float4 tc2w : TEXCOORD2;\n"
         "           float4 quat : TEXCOORD3; float4 view : TEXCOORD4; };\n"
         "O main(I i) {\n";
    for (int r = 0; r < 16; r++) put(o, "    v%d = 0; t%d = 0; q%d = 0;\n", r, r, r);
    for (uint32_t i = 0; i < l.input_count; i++) {
        if ((l.fixed_inputs >> i) & 1) put(o, "    v%u = F[%u];\n", l.input_registers[i] & 15, i);
        else put(o, "    v%u = i.a%u;\n", l.input_registers[i] & 15, i);
    }
    o += "    a0 = 0; cx = 0; cy = 0;\n"
         "    prog();\n";
    // saidas -> semanticas (mesma ordem do shade(): a ultima escrita vence)
    o += "    float s[24] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};\n";
    for (uint32_t c = 0; c < l.component_count && c < 28; c++)
        if (l.comp[c][2] < SEMANTIC_COUNT)
            put(o, "    s[%u] = q%u.%c;\n", l.comp[c][2], l.comp[c][0] & 15, XYZW[l.comp[c][1] & 3]);
    // como o to_gpu: z da tela = -z (recorte do D3D 0..w = os planos z <= 0 e z >= -w do PICA)
    put(o, "    float w = s[%d];\n", POS + 3);
    put(o, "    O ov;\n"
           "    ov.p = float4(s[%d] * K.x + w * K.y, s[%d] * K.z + w * K.w, -s[%d], w);\n",
        POS, POS + 1, POS + 2);
    put(o, "    ov.color = min(abs(float4(s[%d], s[%d], s[%d], s[%d])), 1.0);\n", COLOR, COLOR + 1, COLOR + 2, COLOR + 3);
    put(o, "    ov.tc01 = float4(s[%d], s[%d], s[%d], s[%d]);\n", TEX0, TEX0 + 1, TEX1, TEX1 + 1);
    put(o, "    ov.tc2w = float4(s[%d], s[%d], s[%d], w);\n", TEX2, TEX2 + 1, TEX0_W);
    put(o, "    ov.quat = float4(s[%d], s[%d], s[%d], s[%d]);\n", QUAT, QUAT + 1, QUAT + 2, QUAT + 3);
    put(o, "    ov.view = float4(s[%d], s[%d], s[%d], s[%d] * Dz.x + w * Dz.y);\n", VIEW, VIEW + 1, VIEW + 2, POS + 2);
    o += "    return ov;\n}\n";
    return o;
}

}  // namespace pica
