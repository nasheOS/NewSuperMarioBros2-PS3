// Portado de runtime/src/kernel/kernel.cpp do Clockwork (MIT, (c) 2026 watchmakerers).
#include "../core/diag.h"
#include "kernel.h"
#include "../core/log.h"
#include "../core/mem.h"

#if !defined(_XBOX) && !defined(_PS3)
#include <mmsystem.h>  // timeBeginPeriod
#pragma comment(lib, "winmm.lib")
#endif

namespace kernel {

volatile uint32_t running_guest = 0;
TimerCost cost_timers = {0, 0, 0}, cost_audio = {0, 0, 0}, cost_vblank = {0, 0, 0};

namespace {
struct Process : Object {
    const char *type_name() const override { return "Process"; }
};

uint64_t g_start_ns = 0;

#if defined(_XBOX)
const uint32_t GUEST_STACK = 2 * 1024 * 1024;  // pilha do host de cada thread do jogo (codigo recompilado aninha)
// threads do jogo no hardware thread 2 (nucleo 1): so uma roda por vez; o 0 fica com a imagem, o 4 com os timers e
// o 5 com o XAudio2; as faixas do PICA usam 3, 0, 5 e 1 enquanto o jogo espera a GPU
const int GUEST_HW_THREAD = 2;
#else
const uint32_t GUEST_STACK = 16 * 1024 * 1024;
const int GUEST_HW_THREAD = -1;
#endif

Thread *pick_next() {
    Thread *best = nullptr;
    for (size_t i = 0; i < k().threads.size(); i++) {
        Thread *t = k().threads[i].get();
        if (t->state == T_READY && (!best || t->priority < best->priority)) best = t;
    }
    return best;
}

void switch_to(Thread *next) {
    k().current = next;
    running_guest = next ? next->id : 0;
    if (next) {
        next->state = T_RUNNING;
        next->wake.set();
    }
}

void wait_until_current(Thread *t, os::Lock &lk) {
    while (k().current != t) {
        lk.unlock();
        diag::set("kernel: esperando a vez da thread do jogo", t->id);
        t->wake.wait(0xFFFFFFFFu);
        diag::set("kernel: esperando a trava (vez recebida)", t->id);
        lk.lock();
    }
}

void rotate_to_back(Thread *t) {
    std::vector<std::shared_ptr<Thread> > &ts = k().threads;
    for (size_t i = 0; i < ts.size(); i++) {
        if (ts[i].get() == t) {
            std::rotate(ts.begin() + i, ts.begin() + i + 1, ts.end());
            return;
        }
    }
}

void timer_loop(void *) {
    os::Lock lk(k().lock);
    for (;;) {
        std::multimap<uint64_t, std::function<void()> > &timers = k().timers;
        if (timers.empty()) {
            lk.unlock();
            k().timer_wake.wait(0xFFFFFFFFu);
            lk.lock();
            continue;
        }
        uint64_t now = ticks(), due = timers.begin()->first;
        if (due > now) {
            uint64_t ns = ticks_to_ns(due - now);
            uint32_t ms = uint32_t(std::min<uint64_t>(ns / 1000000ull, 1000ull));
            lk.unlock();
            diag::set("timers: dormindo", ms);
#if defined(_XBOX)
            // sem girar: com prioridade acima do normal, o SwitchToThread em laco (prazo < 1 ms, quase sempre, porque o
            // jogo faz esperas curtas) deixava sem CPU a faixa de vertices do mesmo hardware thread e o desenho parava
            // (teste 05 no console). 1 ms de atraso no maximo num timer.
            k().timer_wake.wait(ms ? ms : 1);
#elif defined(_PS3)
            if (ms) k().timer_wake.wait(ms);
            else os::yield();
#else
            if (ms) k().timer_wake.wait(ms);
            else SwitchToThread();
#endif
            diag::set("timers: esperando a trava");
            lk.lock();
            continue;
        }
        std::function<void()> fn = timers.begin()->second;
        timers.erase(timers.begin());
        diag::set("timers: executando");
        uint64_t t0 = os::now_ns();
        fn();
        cost_timers.add(os::now_ns() - t0);
    }
}

struct ThreadArg {
    std::shared_ptr<Thread> t;
};

void thread_main(void *p) {
    std::shared_ptr<Thread> t = ((ThreadArg *)p)->t;
    delete (ThreadArg *)p;
    os::Lock lk(k().lock);
    wait_until_current(t.get(), lk);
    RecompFn fn = recomp_lookup(t->entry);
    if (!fn) fatal("entrada de thread %08x nao foi recompilada", t->entry);
    lk.unlock();
    diag::set("codigo do jogo", t->entry);
    fn(&t->ctx);
    lk.lock();
    exit_current_thread(lk);
}

bool remove_waiter(std::vector<Thread *> &v, Thread *t) {
    std::vector<Thread *>::iterator it = std::remove(v.begin(), v.end(), t);
    bool any = it != v.end();
    v.erase(it, v.end());
    return any;
}
}  // namespace

uint64_t ns_to_ticks(uint64_t ns) {
    uint64_t s = ns / 1000000000ull;
    return s * TICKS_PER_SECOND + (ns % 1000000000ull) * TICKS_PER_SECOND / 1000000000ull;
}

uint64_t ticks_to_ns(uint64_t t) {
    uint64_t s = t / TICKS_PER_SECOND;
    return s * 1000000000ull + (t % TICKS_PER_SECOND) * 1000000000ull / TICKS_PER_SECOND;
}

uint64_t ticks() { return ns_to_ticks(os::now_ns() - g_start_ns); }

Kernel &k() {
    static Kernel kernel;
    return kernel;
}

// ---- objetos de espera ----

namespace {
struct ThreadPriorityLess {
    bool operator()(Thread *a, Thread *b) const { return a->priority < b->priority; }
};
}  // namespace
void WaitObject::wake_waiters() {
    std::vector<Thread *> ws = waiters;
    std::stable_sort(ws.begin(), ws.end(), ThreadPriorityLess());
    for (size_t w = 0; w < ws.size(); w++) {
        Thread *t = ws[w];
        if (t->state != T_WAITING) continue;
        std::vector<std::shared_ptr<WaitObject> > &objs = t->wait_objects;
        if (t->wait_all) {
            bool any_waits = false;
            for (size_t i = 0; i < objs.size(); i++)
                if (objs[i]->should_wait(t)) any_waits = true;
            if (any_waits) continue;
            for (size_t i = 0; i < objs.size(); i++) objs[i]->acquire(t);
            t->wait_index = 0;
        } else {
            size_t i = 0;
            while (i < objs.size() && objs[i]->should_wait(t)) i++;
            if (i == objs.size()) continue;
            objs[i]->acquire(t);
            t->wait_index = int32_t(i);
        }
        for (size_t i = 0; i < objs.size(); i++) remove_waiter(objs[i]->waiters, t);
        objs.clear();
        t->wait_result = RESULT_OK;
        make_ready(t);
    }
}

void Mutex::acquire(Thread *t) {
    if (owner != t) {
        std::vector<std::weak_ptr<Mutex> > keep;
        for (size_t i = 0; i < t->held.size(); i++) {
            std::shared_ptr<Mutex> m = t->held[i].lock();
            if (m && m->owner == t) keep.push_back(m);
        }
        t->held.swap(keep);
        t->held.push_back(std::static_pointer_cast<Mutex>(shared_from_this()));
    }
    owner = t;
    lock_count++;
}

void Event::signal() {
    signaled = true;
    wake_waiters();
    if (reset == RESET_PULSE) signaled = false;
}

void Timer::fire() {
    signaled = true;
    wake_waiters();
    if (reset == RESET_PULSE) signaled = false;
}

// ---- handles ----

Handle add_handle(const std::shared_ptr<Object> &obj) {
    Handle h = k().next_handle++;
    k().handles[h] = obj;
    return h;
}

std::shared_ptr<Object> get_handle(Handle h) {
    if (h == CURRENT_THREAD) {
        for (size_t i = 0; i < k().threads.size(); i++)
            if (k().threads[i].get() == k().current) return k().threads[i];
        return std::shared_ptr<Object>();
    }
    if (h == CURRENT_PROCESS) {
        static std::shared_ptr<Object> process = std::make_shared<Process>();
        return process;
    }
    std::map<Handle, std::shared_ptr<Object> >::iterator it = k().handles.find(h);
    return it == k().handles.end() ? std::shared_ptr<Object>() : it->second;
}

bool close_handle(Handle h) { return k().handles.erase(h) > 0; }

// ---- escalonamento ----

Thread *current_thread() { return k().current; }

void make_ready(Thread *t) {
    t->state = T_READY;
    t->arbiter = nullptr;
    t->arbiter_addr = 0;
    if (!k().current) switch_to(pick_next());
}

void block_current(os::Lock &lk) {
    Thread *cur = k().current;
    cur->state = T_WAITING;
    switch_to(pick_next());
    wait_until_current(cur, lk);
}

int guest_hw_thread() { return GUEST_HW_THREAD; }

void release_cpu() {
    Thread *cur = k().current;
    if (!cur) return;
    cur->state = T_WAITING;
    cur->wait_id = k().next_wait_id++;
    switch_to(pick_next());
}

void reacquire_cpu(os::Lock &lk, Thread *t) {
    t->state = T_READY;
    if (!k().current) switch_to(pick_next());
    wait_until_current(t, lk);
}

void maybe_preempt(os::Lock &lk) {
    Thread *cur = k().current;
    Thread *best = pick_next();
    if (!cur || !best || best->priority >= cur->priority) return;
    cur->state = T_READY;
    switch_to(best);
    wait_until_current(cur, lk);
}

void yield(os::Lock &lk) {
    Thread *cur = k().current;
    cur->state = T_READY;
    rotate_to_back(cur);
    Thread *next = pick_next();
    if (next == cur) {
        cur->state = T_RUNNING;
        return;
    }
    switch_to(next);
    wait_until_current(cur, lk);
}

void schedule_timer(uint64_t ns, const std::function<void()> &fn) {
    uint64_t due = ticks() + ns_to_ticks(ns);
    k().timers.insert(std::make_pair(due, fn));
    k().timer_wake.set();
}

namespace {
struct Periodic {
    uint64_t period, due;
    std::function<void()> fn;
};
void periodic_tick(const std::shared_ptr<Periodic> &p);
// Functor (antes un lambda; SNC/C++03 no tiene lambdas). Equivalente exacto.
struct PeriodicTick {
    std::shared_ptr<Periodic> p;
    void operator()() const { periodic_tick(p); }
};
void periodic_tick(const std::shared_ptr<Periodic> &p) {
    p->fn();
    p->due += p->period;
    uint64_t now = ticks();
    if (now > p->due + 8 * p->period) p->due = now + p->period;
    PeriodicTick tick;
    tick.p = p;
    k().timers.insert(std::make_pair(p->due, std::function<void()>(tick)));
}
}  // namespace

void schedule_periodic(uint64_t ns, const std::function<void()> &fn) {
    std::shared_ptr<Periodic> p = std::make_shared<Periodic>();
    p->period = ns_to_ticks(ns);
    p->due = ticks() + p->period;
    p->fn = fn;
    { PeriodicTick tick; tick.p = p; k().timers.insert(std::make_pair(p->due, std::function<void()>(tick))); }
    k().timer_wake.set();
}

namespace {
struct WaitTimeoutTick {
    Thread *t;
    uint64_t id;
    void operator()() const {
        if (t->state != T_WAITING || t->wait_id != id) return;
        for (size_t i = 0; i < t->wait_objects.size(); i++) remove_waiter(t->wait_objects[i]->waiters, t);
        t->wait_objects.clear();
        t->wait_result = RESULT_TIMEOUT;
        make_ready(t);
    }
};
}  // namespace
void arm_wait_timeout(Thread *t, int64_t ns) {
    if (ns < 0) return;
    WaitTimeoutTick tick;
    tick.t = t;
    tick.id = t->wait_id;
    schedule_timer(uint64_t(ns), std::function<void()>(tick));
}

void report_timers(double seconds) {
    LOG("timers (com a trava do kernel): %u/s, %.0f ms/s (maior %.1f ms) | audio %.0f ms/s (maior %.1f ms) | vblank "
        "%.0f ms/s (maior %.1f ms)",
        unsigned(cost_timers.n / seconds), cost_timers.ns / 1e6 / seconds, cost_timers.max / 1e6,
        cost_audio.ns / 1e6 / seconds, cost_audio.max / 1e6, cost_vblank.ns / 1e6 / seconds, cost_vblank.max / 1e6);
    TimerCost zero = {0, 0, 0};
    cost_timers = cost_audio = cost_vblank = zero;
    QuietStats q = quiet_stats;
    uint32_t qn = q.now + q.at_svc;
    if (qn)
        LOG("pontos quietos (DSP com o jogo parado): %u/s, %u na hora, %u numa SVC, espera media %.2f ms, maior %.1f ms",
            unsigned(qn / seconds), q.now, q.at_svc, q.at_svc ? q.wait_ns / 1e6 / q.at_svc : 0.0, q.wait_max / 1e6);
    QuietStats qz = {0, 0, 0, 0};
    quiet_stats = qz;
}

void report_bursts(double seconds) {
    os::Lock lk(k().lock);
    std::string line;
    for (size_t i = 0; i < k().threads.size(); i++) {
        Thread *t = k().threads[i].get();
        if (!t->svc_n) continue;
        char b[160];
        _snprintf(b, sizeof(b), " | t%u p%#x: %.0f ms/s, %u svc/s, maior %.1f ms (%08x->%08x)", t->id, t->priority,
                  t->burst_sum / 1e6 / seconds, unsigned(t->svc_n / seconds), t->burst_max / 1e6, t->burst_from,
                  t->burst_to);
        b[sizeof(b) - 1] = 0;
        line += b;
        t->burst_sum = t->burst_max = 0, t->svc_n = 0;
    }
    LOG("threads do jogo (codigo entre SVCs)%s", line.c_str());
}

void dump_threads() {
    static const char *states[] = {"pronta", "rodando", "esperando", "morta"};
    for (size_t i = 0; i < k().threads.size(); i++) {
        Thread *t = k().threads[i].get();
        std::string waits;
        for (size_t j = 0; j < t->wait_objects.size(); j++) {
            waits += " | espera ";
            waits += t->wait_objects[j]->type_name();
            Event *e = dynamic_cast<Event *>(t->wait_objects[j].get());
            if (e) waits += " " + e->name;
        }
        LOG("thread %u prio %#x %s%s: ultima svc %#x em %08x (lr %08x)%s%s", t->id, t->priority, states[t->state],
            t == k().current ? " [atual]" : "", t->last_svc, t->last_svc_addr, t->last_svc_lr, waits.c_str(),
            t->arbiter ? " | arbitro" : "");
    }
}

// ---- threads ----

std::shared_ptr<Thread> create_thread(uint32_t entry, uint32_t arg, uint32_t stack_top, int32_t priority) {
    std::shared_ptr<Thread> t = std::make_shared<Thread>();
    t->id = k().next_thread_id++;
    t->priority = priority;
    t->entry = entry;
    t->ctx.r[0] = arg;
    t->ctx.r[13] = stack_top;
    t->ctx.r[15] = entry;
    t->ctx.tls = mem::TLS_BASE + (t->id - 1) * 0x200;
    if (!mem::is_committed(t->ctx.tls)) mem::commit(mem::page_down(t->ctx.tls), mem::PAGE);
    t->state = T_READY;
    k().threads.push_back(t);
    if (entry) {
        ThreadArg *a = new ThreadArg;
        a->t = t;
        char name[32];
        _snprintf(name, sizeof(name), "guest %u", t->id);
        os::start_thread(thread_main, a, GUEST_STACK, GUEST_HW_THREAD, 0, name);
    }
    return t;
}

void exit_current_thread(os::Lock &lk) {
    Thread *cur = k().current;
    cur->state = T_DEAD;
    LOG_SVC("thread %u saiu", cur->id);
    for (size_t i = 0; i < cur->held.size(); i++) {
        std::shared_ptr<Mutex> m = cur->held[i].lock();
        if (m && m->owner == cur) {
            m->owner = nullptr;
            m->lock_count = 0;
            m->wake_waiters();
        }
    }
    cur->held.clear();
    cur->wake_waiters();
    switch_to(pick_next());
    for (;;) {
        lk.unlock();
        cur->wake.wait(0xFFFFFFFFu);
        lk.lock();
    }
}

// ---- processo ----

void init(const GameImage &game) {
    g_start_ns = os::now_ns();
    uint32_t stack = uint32_t(mem::page_up(game.stack_size));
    mem::commit(mem::STACK_TOP - stack, stack);
    Region r;
    r.size = stack, r.perm = 3, r.state = 0x0B;
    k().regions[mem::STACK_TOP - stack] = r;
    r.size = uint32_t(mem::page_up(game.data_end + game.bss_size)) - mem::CODE_BASE, r.perm = 7, r.state = 0x09;
    k().regions[mem::CODE_BASE] = r;
    mem::commit(mem::VRAM_BASE, mem::VRAM_SIZE);
    r.size = mem::VRAM_SIZE, r.perm = 3, r.state = 0x03;
    k().regions[mem::VRAM_BASE] = r;
    mem::commit(mem::CONFIG_PAGE, 3 * mem::PAGE);
    mem::write32(mem::CONFIG_PAGE + 0x40, 0x04000000);  // APPMEMALLOC: 64 MiB
    mem::write32(mem::SHARED_PAGE + 0x04, 1);           // RUNNING_HW: produto
    uint32_t seed = uint32_t(os::now_ns() / 1000000ull) * 2654435761u;
    for (int i = 0; i < 6; i++) mem::write8(mem::SHARED_PAGE + 0x60 + i, (seed >> (i * 5)) & 0xFF);
    mem::write8(mem::SHARED_PAGE + 0x60, (mem::read8(mem::SHARED_PAGE + 0x60) & 0xFC) | 0x02);
    // DATETIME_0: hora local em ms desde 1900 e o tick em que foi lida
    {
#if defined(_PS3)
        uint64_t ms = os::time_1900_ms();
#else
        SYSTEMTIME st;
        GetLocalTime(&st);
        FILETIME ft;
        SystemTimeToFileTime(&st, &ft);
        uint64_t t100 = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        uint64_t ms = t100 / 10000ull - 9435484800000ull;
#endif
        uint64_t tick = ticks();
        uint32_t words[8] = {uint32_t(ms), uint32_t(ms >> 32), uint32_t(tick), uint32_t(tick >> 32),
                             uint32_t(TICKS_PER_SECOND), 0, 0, 0};
        for (int i = 0; i < 8; i++) mem::write32(mem::SHARED_PAGE + 0x20 + 4 * i, words[i]);
    }
#if defined(_XBOX)
    os::start_thread(timer_loop, nullptr, 256 * 1024, 4, THREAD_PRIORITY_ABOVE_NORMAL, "timers");
#elif defined(_PS3)
    os::start_thread(timer_loop, nullptr, 1024 * 1024, -1, 0, "timers");
#else
    timeBeginPeriod(1);
    os::start_thread(timer_loop, nullptr, 1024 * 1024, -1, THREAD_PRIORITY_ABOVE_NORMAL, "timers");
#endif
}

namespace {
struct QuietReq {
    void (*fn)(void *);
    void *arg;
    bool done;
};
QuietReq *g_quiet = nullptr;  // com a trava do kernel
os::Event g_quiet_done;
}  // namespace

volatile long quiet_pending = 0;
QuietStats quiet_stats = {0, 0, 0, 0};
uint32_t deferred_now = 0, deferred_at_svc = 0;

namespace {
struct Deferred {
    void (*fn)(void *);
    void *arg;
};
std::vector<Deferred> g_deferred, g_deferred_run;  // com a trava do kernel
}  // namespace

void defer_quiet(void (*fn)(void *), void *arg) {
    if (!k().current) {
        fn(arg);
        deferred_now++;
        return;
    }
    Deferred d = {fn, arg};
    g_deferred.push_back(d);
    quiet_pending = 1;
}

void quiet_point() {
    if (!g_deferred.empty()) {
        g_deferred_run.swap(g_deferred);  // na ordem em que vieram
        for (size_t i = 0; i < g_deferred_run.size(); i++) g_deferred_run[i].fn(g_deferred_run[i].arg);
        deferred_at_svc += uint32_t(g_deferred_run.size());
        g_deferred_run.clear();
    }
    QuietReq *q = g_quiet;
    quiet_pending = g_deferred.empty() ? 0 : 1;
    if (!q) return;
    g_quiet = nullptr;
    quiet_pending = g_deferred.empty() ? 0 : 1;
    q->fn(q->arg);
    q->done = true;
    g_quiet_done.set();
}

void run_quiet(void (*fn)(void *), void *arg) {
    uint64_t t0 = os::now_ns();
    os::Lock lk(k().lock);
    if (!k().current) {
        fn(arg);
        quiet_stats.now++;
        return;
    }
    QuietReq q = {fn, arg, false};
    g_quiet = &q;
    quiet_pending = 1;
    while (!q.done) {
        lk.unlock();
        g_quiet_done.wait(2);
        lk.lock();
        if (!q.done && !k().current) quiet_point();  // as threads do jogo pararam todas nesse meio tempo
    }
    uint64_t w = os::now_ns() - t0;
    quiet_stats.at_svc++;
    quiet_stats.wait_ns += w;
    if (w > quiet_stats.wait_max) quiet_stats.wait_max = w;
}

void start(const GameImage &game) {
    os::Lock lk(k().lock);
    if (!recomp_lookup(game.entry)) fatal("ponto de entrada %08x nao foi recompilado", game.entry);
    // a thread principal do jogo ganha uma thread do host propria, com a pilha grande das threads do jogo
    std::shared_ptr<Thread> main = create_thread(game.entry, 0, mem::STACK_TOP, game.main_priority);
    add_handle(main);
    LOG("thread principal comecando em %08x", game.entry);
    switch_to(main.get());
}

}  // namespace kernel
