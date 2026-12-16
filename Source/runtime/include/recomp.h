/*
 * NSMB2-X360: contrato entre o codigo gerado pelo recompilador e o runtime.
 *
 * Derivado de runtime/include/recomp.h do Clockwork (MIT, Copyright (c) 2026 watchmakerers),
 * revisao 3047d9e. Mudancas para o Xbox 360:
 *   - a memoria do convidado (3DS, little-endian) e lida e gravada com inversao de bytes
 *     (lhbrx/lwbrx/sthbrx/stwbrx), porque o Xenon e big-endian;
 *   - compila com o cl 16 do XDK (VS2010) em modo C++ (/TP): sem C99 (nearbyint, trunc),
 *     __forceinline nos auxiliares pequenos (licao JSRF-28 da base);
 *   - contagem de zeros por intrinseco (cntlzw).
 * No PC (verificacao), os mesmos auxiliares usam memcpy, como o original.
 */
#ifndef RECOMP_H
#define RECOMP_H

#include <math.h>
#include <stddef.h>
#if defined(_PS3) && !defined(__STDC_LIMIT_MACROS)
#define __STDC_LIMIT_MACROS 1  // SNC: sin esto <stdint.h> no define INT32_MAX en C++
#endif
#include <stdint.h>
#include <string.h>
#ifndef INT32_MAX
#define INT32_MIN (-2147483647 - 1)
#define INT32_MAX 2147483647
#endif

#if defined(_XBOX)
#include <ppcintrinsics.h>
#endif

#define RECOMP_RESTRICT __restrict
#if defined(_MSC_VER)
#define RECOMP_INLINE static __forceinline
#else
#define RECOMP_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Ctx {
    uint32_t r[16];
    /* flags de condicao, cada um 0 ou 1 */
    uint32_t n, z, c, v;
    /* saturacao (Q) e os quatro bits GE (bit i = GE[i]) */
    uint32_t q, ge;
    /* VFP: s0-s31; d[n] = s[2n] (palavra baixa) e s[2n+1] (alta) */
    uint32_t s[32];
    uint32_t fpscr;
    /* ponteiro de TLS devolvido por `mrc p15, 0, rX, c13, c0, 3` */
    uint32_t tls;
} Ctx;

typedef void (*RecompFn)(Ctx *RECOMP_RESTRICT ctx);

typedef struct RecompEntry {
    uint32_t addr;
    RecompFn fn;
} RecompEntry;
extern const RecompEntry recomp_functions[];
extern const size_t recomp_function_count;

extern uint8_t *recomp_mem;
#if defined(_PS3)
/* La ventana invitada puede reservarse en trozos (la reserva contigua de 512 MiB
 * puede fallar con 80010010): recomp_gptr traduce direccion invitada -> host. */
extern uint8_t *recomp_mem_chunks[8];
extern uint32_t recomp_chunk_shift;
RECOMP_INLINE uint8_t *recomp_gptr(uint32_t a) {
    return recomp_mem_chunks[a >> recomp_chunk_shift] + (a & ((1u << recomp_chunk_shift) - 1u));
}
#else
RECOMP_INLINE uint8_t *recomp_gptr(uint32_t a) { return recomp_mem + a; }
#endif

void recomp_svc(Ctx *ctx, uint32_t imm, uint32_t addr);
/* NSMB2-X360 (NSMB2-15): chamado pelo codigo gerado quando a trava do sistema (0x00115190) le o estado 0, que o
 * jogo trata girando para sempre; o runtime registra e corrige o estado (Tools/xenon_postpass.py insere a chamada) */
void recomp_lock_spin(Ctx *ctx, uint32_t lock);
/* NSMB2-16: fila de buffers de uma voz do nn::snd conferida antes de pendurar um buffer (Voice::AppendWaveBuffer) */
void recomp_snd_queue_guard(Ctx *ctx, uint32_t voice, uint32_t node);
void recomp_call_indirect(Ctx *ctx, uint32_t target);
void recomp_unhandled(Ctx *ctx, uint32_t addr, const char *what);
void recomp_coproc(Ctx *ctx, uint32_t addr, uint32_t raw);

#ifdef RECOMP_TRACE_CALLS
void recomp_trace_enter(const Ctx *ctx, uint32_t addr);
#define RECOMP_ENTER(ctx, addr) recomp_trace_enter(ctx, addr)
#elif defined(RECOMP_TRACE_RING)
/* NSMB2-X360: anel com as ultimas 64 funcoes do jogo que entraram (uma gravacao por chamada). So uma thread do
 * jogo roda por vez, entao o anel e o da thread atual; o vigia do runtime o imprime quando o jogo para. */
extern volatile uint32_t recomp_ring[64];
extern volatile uint32_t recomp_ring_pos;
#define RECOMP_ENTER(ctx, addr) ((void)(recomp_ring[recomp_ring_pos++ & 63u] = (addr)))
#else
#define RECOMP_ENTER(ctx, addr) ((void)0)
#endif

/* ---- memoria do convidado (little-endian, acesso desalinhado permitido) ---- */

#if defined(_XBOX)
/* O otimizador do cl 16 do XDK "dobra" um lwbrx do que um stwbrx acabou de gravar no valor gravado SEM inverter de
   volta (BRE x86_ops.h: o console reiniciou; NSMB2 KNOWN_ISSUES NSMB2-02: reproduzido na sonda, 0xA1B2C3D4 lido como
   0xD4C3B2A1). Barreira de compilador nao impede. Leitura = load volatile comum + inversao (o cl nao dobra);
   gravacao = intrinseco. Base e deslocamento separados ate o acesso para o cl usar a forma indexada (JSRF-13). */
RECOMP_INLINE uint32_t rd32(uint32_t a) { return (uint32_t)_byteswap_ulong(*(const volatile uint32_t *)(recomp_mem + a)); }
RECOMP_INLINE uint32_t rd16(uint32_t a) { return (uint32_t)_byteswap_ushort(*(const volatile uint16_t *)(recomp_mem + a)); }
RECOMP_INLINE void wr32(uint32_t a, uint32_t v) { __storewordbytereverse(v, (int)a, recomp_mem); }
RECOMP_INLINE void wr16(uint32_t a, uint32_t v) { __storeshortbytereverse((unsigned short)v, (int)a, recomp_mem); }
#elif defined(_PS3)
/* PPU is big-endian: guest memory is little-endian. Use memcpy for unaligned-safe access. */
RECOMP_INLINE uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, recomp_gptr(a), 4); return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24); }
RECOMP_INLINE uint32_t rd16(uint32_t a) { uint16_t v; memcpy(&v, recomp_gptr(a), 2); return (uint16_t)((v >> 8) | (v << 8)); }
RECOMP_INLINE void wr32(uint32_t a, uint32_t v) { v = ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24); memcpy(recomp_gptr(a), &v, 4); }
RECOMP_INLINE void wr16(uint32_t a, uint32_t v) { uint16_t h = (uint16_t)((v >> 8) | (v << 8)); memcpy(recomp_gptr(a), &h, 2); }
#else
RECOMP_INLINE uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, recomp_mem + a, 4); return v; }
RECOMP_INLINE uint32_t rd16(uint32_t a) { uint16_t v; memcpy(&v, recomp_mem + a, 2); return v; }
RECOMP_INLINE void wr32(uint32_t a, uint32_t v) { memcpy(recomp_mem + a, &v, 4); }
RECOMP_INLINE void wr16(uint32_t a, uint32_t v) { uint16_t h = (uint16_t)v; memcpy(recomp_mem + a, &h, 2); }
#endif
RECOMP_INLINE uint32_t rd8(uint32_t a) { return recomp_gptr(a)[0]; }
RECOMP_INLINE uint32_t rds16(uint32_t a) { return (uint32_t)(int32_t)(int16_t)rd16(a); }
RECOMP_INLINE uint32_t rds8(uint32_t a) { return (uint32_t)(int32_t)(int8_t)rd8(a); }
RECOMP_INLINE void wr8(uint32_t a, uint32_t v) { recomp_gptr(a)[0] = (uint8_t)v; }

/* ---- deslocamentos por registrador (quantidade = byte baixo do registrador) ---- */

RECOMP_INLINE uint32_t lsl_r(uint32_t v, uint32_t n) { n &= 0xFF; return n >= 32 ? 0 : v << n; }
RECOMP_INLINE uint32_t lsr_r(uint32_t v, uint32_t n) { n &= 0xFF; return n >= 32 ? 0 : v >> n; }
RECOMP_INLINE uint32_t asr_r(uint32_t v, uint32_t n) {
    n &= 0xFF;
    return (uint32_t)((int32_t)v >> (n >= 32 ? 31 : n));
}
RECOMP_INLINE uint32_t ror_r(uint32_t v, uint32_t n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

RECOMP_INLINE uint32_t lsl_rc(uint32_t v, uint32_t n, uint32_t *c) {
    n &= 0xFF;
    if (n == 0) return v;
    if (n < 32) { *c = (v >> (32 - n)) & 1; return v << n; }
    *c = n == 32 ? v & 1 : 0;
    return 0;
}
RECOMP_INLINE uint32_t lsr_rc(uint32_t v, uint32_t n, uint32_t *c) {
    n &= 0xFF;
    if (n == 0) return v;
    if (n < 32) { *c = (v >> (n - 1)) & 1; return v >> n; }
    *c = n == 32 ? v >> 31 : 0;
    return 0;
}
RECOMP_INLINE uint32_t asr_rc(uint32_t v, uint32_t n, uint32_t *c) {
    n &= 0xFF;
    if (n == 0) return v;
    if (n < 32) { *c = (v >> (n - 1)) & 1; return (uint32_t)((int32_t)v >> n); }
    *c = v >> 31;
    return (uint32_t)((int32_t)v >> 31);
}
RECOMP_INLINE uint32_t ror_rc(uint32_t v, uint32_t n, uint32_t *c) {
    n &= 0xFF;
    if (n == 0) return v;
    n &= 31;
    if (n == 0) { *c = v >> 31; return v; }
    v = (v >> n) | (v << (32 - n));
    *c = v >> 31;
    return v;
}

/* ---- aritmetica com flags ---- */

RECOMP_INLINE uint32_t add_cv(uint32_t a, uint32_t b, uint32_t cin, uint32_t *c, uint32_t *v) {
    uint64_t wide = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)wide;
    *c = (uint32_t)(wide >> 32);
    *v = ((a ^ r) & (b ^ r)) >> 31;
    return r;
}

/* ---- saturacao ---- */

RECOMP_INLINE uint32_t sat_s32(int64_t x, uint32_t *q) {
    if (x > INT32_MAX) { *q = 1; return (uint32_t)INT32_MAX; }
    if (x < INT32_MIN) { *q = 1; return (uint32_t)INT32_MIN; }
    return (uint32_t)(int32_t)x;
}
RECOMP_INLINE uint32_t ssat(int32_t x, unsigned bits, uint32_t *q) {
    int64_t hi = ((int64_t)1 << (bits - 1)) - 1, lo = -((int64_t)1 << (bits - 1));
    if (x > hi) { *q = 1; return (uint32_t)hi; }
    if (x < lo) { *q = 1; return (uint32_t)lo; }
    return (uint32_t)x;
}
RECOMP_INLINE uint32_t usat(int32_t x, unsigned bits, uint32_t *q) {
    int64_t hi = ((int64_t)1 << bits) - 1;
    if (x > hi) { *q = 1; return (uint32_t)hi; }
    if (x < 0) { *q = 1; return 0; }
    return (uint32_t)x;
}

/* ---- operacoes paralelas dentro do registrador ---- */

uint32_t recomp_parallel(Ctx *ctx, int prefix, int op, uint32_t a, uint32_t b);
uint32_t recomp_usad8(uint32_t a, uint32_t b);

RECOMP_INLINE uint32_t sel(uint32_t ge, uint32_t a, uint32_t b) {
    uint32_t r = 0;
    int i;
    for (i = 0; i < 4; i++) r |= (((ge >> i) & 1) ? a : b) & (0xFFu << (8 * i));
    return r;
}

RECOMP_INLINE uint32_t clz32(uint32_t v) {
#if defined(_XBOX)
    return (uint32_t)_CountLeadingZeros((long)v);
#else
    uint32_t n = 0;
    if (!v) return 32;
    while (!(v & 0x80000000u)) { v <<= 1; n++; }
    return n;
#endif
}

RECOMP_INLINE uint32_t rev32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}

/* ---- VFP ---- */

RECOMP_INLINE float get_f32(const Ctx *ctx, int n) { float f; memcpy(&f, &ctx->s[n], 4); return f; }
RECOMP_INLINE void set_f32(Ctx *ctx, int n, float f) { memcpy(&ctx->s[n], &f, 4); }
RECOMP_INLINE double get_f64(const Ctx *ctx, int n) {
    uint64_t bits = (uint64_t)ctx->s[2 * n] | ((uint64_t)ctx->s[2 * n + 1] << 32);
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
RECOMP_INLINE void set_f64(Ctx *ctx, int n, double d) {
    uint64_t bits;
    memcpy(&bits, &d, 8);
    ctx->s[2 * n] = (uint32_t)bits;
    ctx->s[2 * n + 1] = (uint32_t)(bits >> 32);
}

RECOMP_INLINE void vfp_cmp(Ctx *ctx, double a, double b) {
    uint32_t nzcv;
    if (a != a || b != b) nzcv = 0x3;
    else if (a == b) nzcv = 0x6;
    else if (a < b) nzcv = 0x8;
    else nzcv = 0x2;
    ctx->fpscr = (ctx->fpscr & 0x0FFFFFFFu) | (nzcv << 28);
}

/* trunc e nearbyint nao existem no math.h do VS2010; arredondamento par como o VFP no modo padrao */
RECOMP_INLINE double recomp_trunc(double x) { return x < 0 ? ceil(x) : floor(x); }
RECOMP_INLINE double recomp_rint(double x) {
    const double big = 4503599627370496.0; /* 2^52: acima disso todo double ja e inteiro */
    volatile double t;
    if (x >= 0) { if (x >= big) return x; t = x + big; return t - big; }
    if (x <= -big) return x;
    t = x - big;
    return t + big;
}

RECOMP_INLINE uint32_t vfp_to_s32(double x, int round_zero) {
    if (x != x) return 0;
    x = round_zero ? recomp_trunc(x) : recomp_rint(x);
    if (x >= 2147483647.0) return 0x7FFFFFFFu;
    if (x <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)x;
}
RECOMP_INLINE uint32_t vfp_to_u32(double x, int round_zero) {
    if (x != x) return 0;
    x = round_zero ? recomp_trunc(x) : recomp_rint(x);
    if (x >= 4294967295.0) return 0xFFFFFFFFu;
    if (x <= 0.0) return 0;
    return (uint32_t)x;
}

#ifdef __cplusplus
}
#endif

#endif
