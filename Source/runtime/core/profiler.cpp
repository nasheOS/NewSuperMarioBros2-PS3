// Perfil por amostragem (teste 08): a cada ~1 ms uma thread do host olha, sem travar nada, qual thread do jogo tem a
// vez, onde cada thread do host esta (marcas do diag) e qual foi a ultima funcao do jogo que entrou (anel do
// RECOMP_TRACE_RING). A cada 10 s grava no log as porcentagens. Serve para saber no console, sem depurador, se o jogo
// esta parado esperando algo (nenhuma thread com a vez), rodando codigo (e quais funcoes) ou preso num servico/trava.
#include "diag.h"
#include "base.h"
#include "log.h"
#include "os.h"
#include "../include/recomp.h"
#include "../kernel/kernel.h"

#include <algorithm>
#include <string>
#include <vector>

namespace profiler {

namespace {
const uint32_t FN_SLOTS = 4096;
const int MAX_GUEST = 64, MAX_HOST = 64, WHERE_SLOTS = 12;  // Teste 18: 12 (marcas finas do desenho)

struct FnCount {
    uint32_t addr, n;
};
struct WhereCount {
    const char *where;
    uint32_t n;
};

FnCount g_fn[FN_SLOTS];
uint32_t g_fn_lost = 0;
WhereCount g_where[MAX_HOST][WHERE_SLOTS];
uint32_t g_where_other[MAX_HOST];
uint32_t g_guest[MAX_GUEST], g_guest_code[MAX_GUEST], g_none = 0, g_samples = 0;
int g_slot_of[MAX_GUEST];

void count_fn(uint32_t addr) {
    uint32_t h = (addr * 2654435761u) >> 20;
    for (uint32_t i = 0; i < 64; i++) {
        FnCount &e = g_fn[(h + i) & (FN_SLOTS - 1)];
        if (e.n && e.addr == addr) {
            e.n++;
            return;
        }
        if (!e.n) {
            e.addr = addr;
            e.n = 1;
            return;
        }
    }
    g_fn_lost++;
}

void count_where(int slot, const char *where) {
    if (!where) where = "?";
    WhereCount *w = g_where[slot];
    for (int i = 0; i < WHERE_SLOTS; i++) {
        if (w[i].n && w[i].where == where) {
            w[i].n++;
            return;
        }
        if (!w[i].n) {
            w[i].where = where;
            w[i].n = 1;
            return;
        }
    }
    g_where_other[slot]++;
}

// a thread do host de cada thread do jogo se registra como "guest N" (kernel::create_thread)
int slot_of(uint32_t gid) {
    if (g_slot_of[gid] >= 0) return g_slot_of[gid];
    char want[24];
    _snprintf(want, sizeof(want), "guest %u", gid);
    want[sizeof(want) - 1] = 0;
    int n = diag::slot_count();
    for (int i = 0; i < n; i++)
        if (strcmp(diag::slot_name(i), want) == 0) return g_slot_of[gid] = i;
    return -1;
}

double pct(uint32_t n) { return g_samples ? 100.0 * n / g_samples : 0.0; }

void report(double seconds, uint32_t calls) {
    std::string line;
    char b[160];
    for (int g = 1; g < MAX_GUEST; g++) {
        if (!g_guest[g]) continue;
        _snprintf(b, sizeof(b), " | t%d %.1f%% (codigo do jogo %.1f%%)", g, pct(g_guest[g]), pct(g_guest_code[g]));
        b[sizeof(b) - 1] = 0;
        line += b;
    }
    LOG("perfil: %u amostras em %.1f s; nenhuma thread do jogo com a vez %.1f%%%s", g_samples, seconds, pct(g_none),
        line.c_str());

    std::vector<std::pair<uint32_t, uint32_t> > fns;
    uint32_t in_code = 0;
    for (uint32_t i = 0; i < FN_SLOTS; i++)
        if (g_fn[i].n) fns.push_back(std::make_pair(g_fn[i].n, g_fn[i].addr)), in_code += g_fn[i].n;
    std::sort(fns.rbegin(), fns.rend());
    line.clear();
    for (size_t i = 0; i < fns.size() && i < 16; i++) {
        _snprintf(b, sizeof(b), " %08x=%.1f%%", fns[i].second, pct(fns[i].first));
        b[sizeof(b) - 1] = 0;
        line += b;
    }
    LOG("perfil: %u chamadas de funcao do jogo/s; ultima funcao que entrou, quando o jogo roda codigo (%.1f%%):%s",
        unsigned(calls / seconds), pct(in_code), line.c_str());

    int n = diag::slot_count();
    for (int s = 0; s < n; s++) {
        std::vector<std::pair<uint32_t, const char *> > ws;
        for (int i = 0; i < WHERE_SLOTS; i++)
            if (g_where[s][i].n) ws.push_back(std::make_pair(g_where[s][i].n, g_where[s][i].where));
        if (ws.empty()) continue;
        std::sort(ws.rbegin(), ws.rend());
        // threads paradas o tempo todo no mesmo lugar (threads do jogo sem a vez, o proprio perfil) so enchem o log
        if (ws[0].first >= g_samples - g_samples / 200 && (strcmp(ws[0].second, "kernel: esperando a vez da thread do jogo") == 0 ||
                                                           strcmp(ws[0].second, "inicio") == 0))
            continue;
        line.clear();
        for (size_t i = 0; i < ws.size() && i < 8; i++) {
            _snprintf(b, sizeof(b), " | %s %.0f%%", ws[i].second, pct(ws[i].first));
            b[sizeof(b) - 1] = 0;
            line += b;
        }
        if (g_where_other[s]) {
            _snprintf(b, sizeof(b), " | outras %.0f%%", pct(g_where_other[s]));
            b[sizeof(b) - 1] = 0;
            line += b;
        }
        LOG("perfil host \"%s\"%s", diag::slot_name(s), line.c_str());
    }
    log_flush();
}

void reset() {
    memset(g_fn, 0, sizeof(g_fn));
    memset(g_where, 0, sizeof(g_where));
    memset(g_where_other, 0, sizeof(g_where_other));
    memset(g_guest, 0, sizeof(g_guest));
    memset(g_guest_code, 0, sizeof(g_guest_code));
    g_none = g_samples = g_fn_lost = 0;
}

uint32_t ring_pos() {
#if defined(RECOMP_TRACE_RING)
    return recomp_ring_pos;
#else
    return 0;
#endif
}

void run(void *) {
    for (int i = 0; i < MAX_GUEST; i++) g_slot_of[i] = -1;
    reset();
    uint64_t since = os::now_ns();
    uint32_t ring_since = ring_pos();
    for (;;) {
        os::sleep_ms(1);
        g_samples++;
        int n = diag::slot_count();
        for (int s = 0; s < n && s < MAX_HOST; s++) count_where(s, diag::slot_where(s));
        uint32_t gid = kernel::running_guest;
        if (!gid || gid >= uint32_t(MAX_GUEST)) {
            g_none++;
        } else {
            g_guest[gid]++;
            int s = slot_of(gid);
            const char *w = s >= 0 ? diag::slot_where(s) : nullptr;
            if (w && strcmp(w, "codigo do jogo") == 0) {
                g_guest_code[gid]++;
#if defined(RECOMP_TRACE_RING)
                count_fn(recomp_ring[(recomp_ring_pos - 1) & 63u]);
#endif
            }
        }
        uint64_t now = os::now_ns();
        if (now - since >= 10000000000ull) {
            uint32_t ring = ring_pos();
            report(double(now - since) / 1e9, ring - ring_since);
            reset();
            since = now;
            ring_since = ring;
        }
    }
}
}  // namespace

void start() {
#if defined(_XBOX)
    os::start_thread(run, nullptr, 64 * 1024, 1, THREAD_PRIORITY_ABOVE_NORMAL, "perfil");
#elif defined(_PS3)
    os::start_thread(run, nullptr, 256 * 1024, -1, 0, "perfil");  // prioridad la mapea os_ps3
#else
    os::start_thread(run, nullptr, 256 * 1024, -1, THREAD_PRIORITY_ABOVE_NORMAL, "perfil");
#endif
}

}  // namespace profiler
