// NSMB2-15: a trava de secao critica do sistema do jogo (0x00115190, usada por CriticalSection::Enter em 0x00115278)
// guarda numa palavra: positivo = livre (n - 1 threads contadas esperando), negativo = presa (-1 - esperando), e o
// estado 0, que o codigo do jogo trata girando sem chamar nenhuma SVC. Uma thread que espera e e acordada calcula
// 1 - estado; com estado 1 ela fica dona deixando 0, e dai em diante toda thread que chega gira para sempre (o
// desbloqueio de 0 da 0). No 3DS isso nao acontece; no console (teste 09) aconteceu: a thread 10 girou 100% do tempo
// e o jogo congelou. Como as threads do jogo so trocam nas SVCs, o giro nunca termina.
//
// O codigo gerado chama recomp_lock_spin no ramo do estado 0 (Tools/xenon_postpass.py). Aqui: grava no log o estado,
// o dono, quem espera e o historico de ArbitrateAddress desse endereco (para achar a causa), e conserta o estado:
// CriticalSection com dono -> -1 (presa, ninguem contado; quem chega se conta e espera o desbloqueio); sem dono -> 1
// (livre, como a libctru trata o 0).
#include "kernel.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../include/recomp.h"

namespace kernel {

namespace {
struct ArbNote {
    uint64_t ns;
    uint32_t addr, type, thread, woken;
    int32_t value, before;
};
const uint32_t ARB_NOTES = 512;
ArbNote g_arb[ARB_NOTES];
uint32_t g_arb_pos = 0;

const uint32_t CS_ENTER_RETURN = 0x00115298u;  // retorno da chamada em CriticalSection::Enter

uint32_t thread_of_tls(uint32_t tls) {
    if (tls < mem::TLS_BASE || (tls - mem::TLS_BASE) % 0x200) return 0;
    return (tls - mem::TLS_BASE) / 0x200 + 1;
}

// decide o estado consertado; devolve 0 se o estado nao e mais 0
int32_t repair(uint32_t lock, bool cs, uint32_t *owner_tls) {
    if (int32_t(mem::read32(lock)) != 0) return 0;
    *owner_tls = cs ? mem::read32(lock + 4) : 0;
    int32_t fixed = (cs && *owner_tls) ? -1 : 1;
    mem::write32(lock, uint32_t(fixed));
    return fixed;
}
}  // namespace

void note_arbiter(uint32_t addr, uint32_t type, int32_t value, uint32_t thread, int32_t before, uint32_t woken) {
    ArbNote &n = g_arb[g_arb_pos++ % ARB_NOTES];
    n.ns = os::now_ns(), n.addr = addr, n.type = type, n.value = value, n.thread = thread, n.before = before;
    n.woken = woken;
}

void dump_arbiter(uint32_t addr) {
    uint32_t shown = 0, end = g_arb_pos, start = end > ARB_NOTES ? end - ARB_NOTES : 0;
    uint64_t now = os::now_ns();
    for (uint32_t i = end; i-- > start && shown < 24;) {
        const ArbNote &n = g_arb[i % ARB_NOTES];
        if (n.addr != addr) continue;
        shown++;
        if (n.type >= 100)
            LOG("  arbitro %08x ha %.1f ms: thread %u voltou da espera (tipo %u), palavra %d, resultado %08x", n.addr,
                (now - n.ns) / 1e6, n.thread, n.type - 100, n.before, n.woken);
        else
            LOG("  arbitro %08x ha %.1f ms: thread %u tipo %u valor %d, palavra %d, %s %u", n.addr, (now - n.ns) / 1e6,
                n.thread, n.type, n.value, n.before, n.type == 0 ? "acordou" : "esperou", n.woken);
    }
    if (!shown) LOG("  (nenhuma operacao de ArbitrateAddress nesse endereco nas ultimas %u)", ARB_NOTES);
}

bool selftest_lock_spin() {
    // uma CriticalSection falsa no fim da pilha principal (ainda nao usada no inicio): sem dono -> 1; com dono -> -1
    uint32_t cs = mem::STACK_TOP - 0x40, owner = 0;
    uint32_t saved[3] = {mem::read32(cs), mem::read32(cs + 4), mem::read32(cs + 8)};
    mem::write32(cs, 0), mem::write32(cs + 4, 0), mem::write32(cs + 8, 0);
    bool ok = repair(cs, true, &owner) == 1 && mem::read32(cs) == 1;
    mem::write32(cs, 0), mem::write32(cs + 4, mem::TLS_BASE + 0x200);
    ok = ok && repair(cs, true, &owner) == -1 && int32_t(mem::read32(cs)) == -1 && thread_of_tls(owner) == 2;
    ok = ok && repair(cs, true, &owner) == 0;  // estado ja nao e 0: nada muda
    mem::write32(cs, 0);
    ok = ok && repair(cs, false, &owner) == 1;
    mem::write32(cs, saved[0]), mem::write32(cs + 4, saved[1]), mem::write32(cs + 8, saved[2]);
    LOG("autoteste trava do jogo (estado 0 consertado): %s", ok ? "OK" : "FALHOU");
    return ok;
}

}  // namespace kernel

extern "C" void recomp_lock_spin(Ctx *ctx, uint32_t lock) {
    using namespace kernel;
    os::Lock lk(k().lock);
    bool cs = ctx->r[14] == CS_ENTER_RETURN;
    uint32_t owner = 0, count = cs ? mem::read32(lock + 8) : 0;
    int32_t fixed = repair(lock, cs, &owner);
    if (!fixed) return;
    static uint32_t told = 0;
    if (told++ >= 20) return;
    Thread *t = current_thread();
    std::string waiting;
    for (size_t i = 0; i < k().threads.size(); i++) {
        Thread *w = k().threads[i].get();
        if (w->state == T_WAITING && w->arbiter && w->arbiter_addr == lock) {
            char b[16];
            _snprintf(b, sizeof(b), " t%u", w->id);
            b[sizeof(b) - 1] = 0;
            waiting += b;
        }
    }
    LOG("[trava] thread %u girava na trava do jogo %08x (estado 0, chamada de %08x)%s: dono %s t%u (tls %08x, "
        "contagem %u); esperando nela:%s -> estado %d",
        t ? t->id : 0, lock, ctx->r[14], cs ? " CriticalSection" : "", owner ? "" : "nenhum", thread_of_tls(owner),
        owner, count, waiting.empty() ? " ninguem" : waiting.c_str(), fixed);
    dump_arbiter(lock);
    log_flush();
}
