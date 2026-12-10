#include "diag.h"
#include "pool.h"
#include "os.h"

#if defined(_XBOX)
#include <ppcintrinsics.h>
// no Xbox 360 as funcoes Interlocked* nao tem barreira: lwsync antes de publicar (Lockless Programming
// Considerations for Xbox 360 and Microsoft Windows)
#define POOL_BARRIER() __lwsync()
#else
#define POOL_BARRIER() MemoryBarrier()
#endif

namespace os {

struct Pool {
    int lanes;
    void (*job)(int, int, void *);
    void *arg;
    HANDLE start[16];
    HANDLE done;
    volatile LONG pending;
    struct Lane {
        Pool *pool;
        int index;
    } lane[16];
};

namespace {
void lane_main(void *p) {
    Pool::Lane *l = (Pool::Lane *)p;
    Pool *pool = l->pool;
    for (;;) {
        diag::set("faixa: esperando trabalho");
        WaitForSingleObject(pool->start[l->index], INFINITE);
        diag::set("faixa: trabalhando");
        pool->job(l->index, pool->lanes, pool->arg);
        POOL_BARRIER();
        if (InterlockedDecrement(&pool->pending) == 0) SetEvent(pool->done);
    }
}
}  // namespace

Pool *make_pool(int lanes, const int *hw_threads, const char *name) {
    Pool *p = new Pool;
    p->lanes = clampv(lanes, 1, 16);
    p->job = nullptr;
    p->arg = nullptr;
    p->pending = 0;
    p->done = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (int i = 1; i < p->lanes; i++) {
        p->start[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
        p->lane[i].pool = p;
        p->lane[i].index = i;
        start_thread(lane_main, &p->lane[i], 256 * 1024, hw_threads ? hw_threads[i] : -1, 0, name);
    }
    return p;
}

int pool_lanes(const Pool *p) { return p->lanes; }

void pool_run(Pool *p, void (*fn)(int, int, void *), void *arg) {
    if (p->lanes <= 1) {
        fn(0, 1, arg);
        return;
    }
    p->job = fn;
    p->arg = arg;
    p->pending = p->lanes - 1;
    POOL_BARRIER();
    for (int i = 1; i < p->lanes; i++) SetEvent(p->start[i]);
    fn(0, p->lanes, arg);
    // exatamente um SetEvent por rodada (quando o contador chega a zero): esperar sempre, nunca pular
    diag::set("faixas: esperando as outras", (uint32_t)p->pending);
    WaitForSingleObject(p->done, INFINITE);
    diag::set("faixas: rodada feita");
    POOL_BARRIER();
}

}  // namespace os
