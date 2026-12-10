#include "diag.h"
#include "pool.h"
#include "os.h"

namespace os {
struct Pool {
    int lanes;
    void (*job)(int, int, void *);
    void *arg;
    Event *start[16];
    Event done;
    volatile LONG pending;
    struct Lane { Pool *pool; int index; } lane[16];
    Pool() : lanes(1), job(0), arg(0), done(false), pending(0) { memset(start, 0, sizeof(start)); }
};
namespace {
void lane_main(void *raw) {
    Pool::Lane *lane = (Pool::Lane *)raw; Pool *p = lane->pool;
    for (;;) {
        diag::set("pool: esperando", (uint32_t)lane->index);
        p->start[lane->index]->wait(0xFFFFFFFFu);
        p->job(lane->index, p->lanes, p->arg);
        MemoryBarrier();
        if (InterlockedDecrement(&p->pending) == 0) p->done.set();
    }
}
}
Pool *make_pool(int lanes, const int *hw_threads, const char *name) {
    (void)hw_threads; Pool *p = new Pool; p->lanes = clampv(lanes, 1, 16);
    for (int i = 1; i < p->lanes; ++i) {
        p->start[i] = new Event(false); p->lane[i].pool = p; p->lane[i].index = i;
        start_thread(lane_main, &p->lane[i], 256 * 1024, -1, 0, name);
    }
    return p;
}
int pool_lanes(const Pool *p) { return p->lanes; }
void pool_run(Pool *p, void (*fn)(int, int, void *), void *arg) {
    if (p->lanes <= 1) { fn(0, 1, arg); return; }
    p->job = fn; p->arg = arg; p->pending = p->lanes - 1; MemoryBarrier();
    for (int i = 1; i < p->lanes; ++i) p->start[i]->set();
    fn(0, p->lanes, arg); p->done.wait(0xFFFFFFFFu); MemoryBarrier();
}
}
