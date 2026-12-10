// Vigia: se o jogo passa 10 s sem nenhuma SVC, grava no log a ultima SVC da thread atual e as ultimas funcoes do jogo
// que entraram (anel do RECOMP_TRACE_RING), e se o jogo esta rodando codigo (o anel anda) ou parado. Serve para achar
// um laco ou uma trava no console e no Xenia sem depurador (licao das bases: log antes de tudo, LM360-26, SOTC-10).
#include "diag.h"
#include "base.h"
#include "log.h"
#include "os.h"
#include "../include/recomp.h"
#include "../kernel/kernel.h"

#if defined(RECOMP_TRACE_RING)
extern "C" {
volatile uint32_t recomp_ring[64];
volatile uint32_t recomp_ring_pos = 0;
}
#endif

namespace watchdog {

volatile LONG svc_count = 0;

namespace {
void watch(void *) {
    LONG last_svc = -1;
    uint32_t last_ring = 0;
    int quiet = 0;
#if !defined(_XBOX) && !defined(_PS3)
    const char *diag_at = getenv("NSMB2_DIAG_AT");
    int diag_left = diag_at ? atoi(diag_at) : -1;
#endif
    for (;;) {
        os::sleep_ms(2000);
#if !defined(_XBOX) && !defined(_PS3)
        if (diag_left > 0 && (diag_left -= 2) <= 0) {
            bool held = kernel::k().lock.try_lock();
            LOG("[vigia] relatorio pedido (NSMB2_DIAG_AT)");
            diag::dump(held ? nullptr : &kernel::k().lock.cs);
            if (held) kernel::k().lock.unlock();
        }
#endif
        LONG now = svc_count;
#if defined(RECOMP_TRACE_RING)
        uint32_t ring = recomp_ring_pos;
#else
        uint32_t ring = 0;
#endif
        if (now != last_svc) {
            last_svc = now;
            quiet = 0;
            last_ring = ring;
            continue;
        }
        quiet += 2;
        if (quiet % 10) continue;
        kernel::Thread *t = kernel::k().current;  // sem a trava: so leitura para diagnostico
        if (t) {
            const Ctx &c = t->ctx;  // os registradores do jogo ficam no Ctx: um retrato do laco em que ele esta
            LOG("[vigia] regs: r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x", c.r[0], c.r[1], c.r[2],
                c.r[3], c.r[4], c.r[5], c.r[6], c.r[7]);
            LOG("[vigia] regs: r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x nzcv=%u%u%u%u", c.r[8], c.r[9],
                c.r[10], c.r[11], c.r[12], c.r[13], c.r[14], c.n, c.z, c.c, c.v);
        }
        if (quiet == 10) {
            // estado de todas as threads, com a trava do kernel se ela estiver livre
            bool locked = kernel::k().lock.try_lock();
            if (!locked) LOG("[vigia] a trava do kernel esta presa; estado lido sem ela");
            kernel::dump_threads();
            if (locked) kernel::k().lock.unlock();
#if !defined(_PS3)
            diag::dump(locked ? nullptr : &kernel::k().lock.cs);
#else
            diag::dump(nullptr);
#endif
        }
        LOG("[vigia] %d s sem SVC (total %ld); thread atual %u: ultima svc %#x em %08x (lr %08x); funcoes chamadas "
            "nesse tempo: %u",
            quiet, (long)now, t ? t->id : 0, t ? t->last_svc : 0, t ? t->last_svc_addr : 0, t ? t->last_svc_lr : 0,
            ring - last_ring);
#if defined(RECOMP_TRACE_RING)
        char line[64 * 10 + 1];
        int n = 0;
        for (uint32_t i = 0; i < 64; i++) n += _snprintf(line + n, sizeof(line) - n, " %08x", recomp_ring[(ring + i) & 63]);
        line[sizeof(line) - 1] = 0;
        LOG("[vigia] ultimas funcoes (antiga -> recente):%s", line);
#endif
        last_ring = ring;
        log_flush();
    }
}
}  // namespace

void start() {
#if defined(_XBOX)
    os::start_thread(watch, nullptr, 64 * 1024, 1, 0, "vigia");
#else
    os::start_thread(watch, nullptr, 256 * 1024, -1, 0, "vigia");
#endif
}

}  // namespace watchdog
