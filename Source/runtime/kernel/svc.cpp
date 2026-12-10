// Despacho de SVCs (chamadas de sistema). Portado de runtime/src/kernel/svc.cpp do Clockwork (MIT, (c) 2026
// watchmakerers). Registradores pela ABI do kernel do 3DS: argumentos em r0-r5, resultado em r0, saidas de r1.
#include "../core/diag.h"
#include "kernel.h"
#include "../core/log.h"
#include "../core/mem.h"
#include "../hle/service.h"

namespace kernel {
namespace {

int64_t s64(uint32_t lo, uint32_t hi) { return int64_t((uint64_t(hi) << 32) | lo); }

// Antes lambdas (SNC/C++03 no los acepta); functors equivalentes.
struct ThreadPriorityLess {
    bool operator()(Thread *a, Thread *b) const { return a->priority < b->priority; }
};
struct TimerTick {
    std::weak_ptr<Timer> weak;
    uint64_t gen;
    std::shared_ptr<std::function<void()> > tick;
    void operator()() const {
        std::shared_ptr<Timer> tm = weak.lock();
        if (!tm || tm->generation != gen) return;
        tm->fire();
        if (tm->interval_ns) schedule_timer(tm->interval_ns, *tick);
    }
};

const uint32_t MEMOP_FREE = 1, MEMOP_COMMIT = 3, MEMOP_PROTECT = 6;
const uint32_t MEMOP_LINEAR = 0x10000;
const uint32_t MEMSTATE_FREE = 0, MEMSTATE_PRIVATE = 5, MEMSTATE_CONTINUOUS = 6;

uint32_t control_memory(Ctx *c) {
    uint32_t op = c->r[0], addr0 = c->r[1], size = c->r[3], perm = c->r[4];
    uint32_t kind = op & 0xFF;
    size = uint32_t(mem::page_up(size));
    Kernel &kk = k();
    switch (kind) {
    case MEMOP_COMMIT: {
        uint32_t addr;
        Region r;
        r.size = size, r.perm = perm;
        if (op & MEMOP_LINEAR) {
            addr = addr0 ? addr0 : mem::LINEAR_BASE + kk.linear_used;
            if (!addr0) kk.linear_used += size;
            r.state = MEMSTATE_CONTINUOUS;
        } else {
            addr = addr0;
            if (addr < mem::HEAP_BASE || addr + size > mem::STACK_TOP - 0x01000000) return RESULT_INVALID_COMBINATION;
            r.state = MEMSTATE_PRIVATE;
            kk.heap_size = std::max(kk.heap_size, addr + size - mem::HEAP_BASE);
        }
        kk.regions[addr] = r;
        mem::commit(addr, size);
        c->r[1] = addr;
        LOG_SVC("ControlMemory commit %08x+%08x%s", addr, size, op & MEMOP_LINEAR ? " (linear)" : "");
        return RESULT_OK;
    }
    case MEMOP_FREE:
        mem::decommit(addr0, size);
        kk.regions.erase(addr0);
        c->r[1] = addr0;
        LOG_SVC("ControlMemory free %08x+%08x", addr0, size);
        return RESULT_OK;
    case MEMOP_PROTECT:
        c->r[1] = addr0;
        return RESULT_OK;
    default:
        fatal("ControlMemory op %#x (addr0=%08x addr1=%08x size=%08x) nao implementado", op, addr0, c->r[2], size);
    }
}

uint32_t query_memory(Ctx *c) {
    uint32_t addr = c->r[2];
    for (std::map<uint32_t, Region>::iterator it = k().regions.begin(); it != k().regions.end(); ++it) {
        if (addr >= it->first && addr < it->first + it->second.size) {
            c->r[1] = it->first;
            c->r[2] = it->second.size;
            c->r[3] = it->second.perm;
            c->r[4] = it->second.state;
            c->r[5] = 0;
            return RESULT_OK;
        }
    }
    std::map<uint32_t, Region>::iterator next = k().regions.upper_bound(addr);
    uint32_t base = mem::page_down(addr);
    c->r[1] = base;
    c->r[2] = next == k().regions.end() ? mem::PAGE : next->first - base;
    c->r[3] = 0;
    c->r[4] = MEMSTATE_FREE;
    c->r[5] = 0;
    return RESULT_OK;
}

uint32_t wait_on(os::Lock &lk, std::vector<std::shared_ptr<WaitObject> > objs, bool wait_all, int64_t timeout,
                 int32_t *index) {
    Thread *t = current_thread();
    bool ready_all = true, ready_any = false;
    size_t first_ready = objs.size();
    for (size_t i = 0; i < objs.size(); i++) {
        bool r = !objs[i]->should_wait(t);
        ready_all = ready_all && r;
        if (r && !ready_any) {
            ready_any = true;
            first_ready = i;
        }
    }
    if (wait_all ? ready_all : ready_any) {
        if (wait_all) {
            for (size_t i = 0; i < objs.size(); i++) objs[i]->acquire(t);
            *index = 0;
        } else {
            objs[first_ready]->acquire(t);
            *index = int32_t(first_ready);
        }
        return RESULT_OK;
    }
    if (timeout == 0) return RESULT_TIMEOUT;
    for (size_t i = 0; i < objs.size(); i++) objs[i]->waiters.push_back(t);
    t->wait_objects.swap(objs);
    t->wait_all = wait_all;
    t->wait_id = k().next_wait_id++;
    arm_wait_timeout(t, timeout);
    block_current(lk);
    *index = t->wait_index;
    return t->wait_result;
}

uint32_t wait_sync1(os::Lock &lk, Ctx *c) {
    std::shared_ptr<WaitObject> obj = get<WaitObject>(c->r[0]);
    if (!obj) return RESULT_INVALID_HANDLE;
    std::vector<std::shared_ptr<WaitObject> > v(1, obj);
    int32_t index;
    return wait_on(lk, v, false, s64(c->r[2], c->r[3]), &index);
}

uint32_t wait_sync_n(os::Lock &lk, Ctx *c) {
    uint32_t list = c->r[1], count = c->r[2];
    bool wait_all = c->r[3] != 0;
    int64_t timeout = s64(c->r[0], c->r[4]);
    std::vector<std::shared_ptr<WaitObject> > objs;
    for (uint32_t i = 0; i < count; i++) {
        std::shared_ptr<WaitObject> obj = get<WaitObject>(mem::read32(list + i * 4));
        if (!obj) return RESULT_INVALID_HANDLE;
        objs.push_back(obj);
    }
    if (objs.empty()) {
        if (timeout != 0) {
            Thread *t = current_thread();
            t->wait_id = k().next_wait_id++;
            arm_wait_timeout(t, timeout);
            block_current(lk);
        }
        return RESULT_TIMEOUT;
    }
    int32_t index = -1;
    uint32_t r = wait_on(lk, objs, wait_all, timeout, &index);
    c->r[1] = uint32_t(index);
    return r;
}

uint32_t arbitrate(os::Lock &lk, Ctx *c) {
    std::shared_ptr<AddressArbiter> arb = get<AddressArbiter>(c->r[0]);
    if (!arb) return RESULT_INVALID_HANDLE;
    uint32_t addr = c->r[1], type = c->r[2];
    int32_t value = int32_t(c->r[3]);
    int64_t timeout = s64(c->r[4], c->r[5]);
    Thread *t = current_thread();
    switch (type) {
    case 0: {  // sinaliza ate `value` threads (todas se negativo), maior prioridade primeiro
        std::vector<Thread *> ws;
        for (size_t i = 0; i < k().threads.size(); i++) {
            Thread *th = k().threads[i].get();
            if (th->state == T_WAITING && th->arbiter == arb.get() && th->arbiter_addr == addr) ws.push_back(th);
        }
        std::stable_sort(ws.begin(), ws.end(), ThreadPriorityLess());
        if (value >= 0 && ws.size() > size_t(value)) ws.resize(size_t(value));
        for (size_t i = 0; i < ws.size(); i++) {
            ws[i]->wait_result = RESULT_OK;
            make_ready(ws[i]);
        }
        note_arbiter(addr, type, value, t ? t->id : 0, int32_t(mem::read32(addr)), uint32_t(ws.size()));
        return RESULT_OK;
    }
    case 1:
    case 2:
    case 3:
    case 4: {
        int32_t current = int32_t(mem::read32(addr));
        note_arbiter(addr, type, value, t ? t->id : 0, current, current < value);
        if (current >= value) return RESULT_OK;
        if (type == 2 || type == 4) mem::write32(addr, uint32_t(current - 1));
        t->arbiter = arb.get();
        t->arbiter_addr = addr;
        t->wait_id = k().next_wait_id++;
        if (type >= 3) arm_wait_timeout(t, timeout);
        block_current(lk);
        note_arbiter(addr, 100 + type, value, t->id, int32_t(mem::read32(addr)), t->wait_result);
        return t->wait_result;
    }
    default:
        fatal("ArbitrateAddress tipo %u", type);
    }
}

uint32_t resource_limit_values(Ctx *c, bool current) {
    uint32_t out = c->r[0], names = c->r[2], count = c->r[3];
    for (uint32_t i = 0; i < count; i++) {
        uint32_t name = mem::read32(names + i * 4);
        int64_t v = 0;
        switch (name) {
        case 0: v = current ? 0 : 0x18; break;
        case 1: v = current ? k().heap_size + k().linear_used : 0x04000000; break;
        case 2: v = current ? int64_t(k().threads.size()) : 32; break;
        case 3: v = current ? 0 : 32; break;
        case 4: v = current ? 0 : 32; break;
        case 5: v = current ? 0 : 8; break;
        case 6: v = current ? 0 : 8; break;
        case 7: v = current ? 0 : 16; break;
        case 8: v = current ? 0 : 2; break;
        case 9: v = current ? 0 : 1000; break;
        default: break;
        }
        mem::write64(out + i * 8, uint64_t(v));
    }
    return RESULT_OK;
}

std::string read_cstring(uint32_t addr, size_t max) {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        char ch = char(mem::read8(addr + uint32_t(i)));
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}

uint32_t dispatch(os::Lock &lk, Ctx *c, uint32_t svc, uint32_t addr) {
    switch (svc) {
    case 0x01: return control_memory(c);
    case 0x02: return query_memory(c);
    case 0x03:
        LOG("o processo saiu (svcExitProcess)");
        log_flush();
        for (;;) os::sleep_ms(1000);
    case 0x08: {
        int32_t prio = int32_t(c->r[0]);
        std::shared_ptr<Thread> t = create_thread(c->r[1], c->r[2], c->r[3], prio);
        LOG_SVC("CreateThread entry=%08x arg=%08x stack=%08x prio=%#x core=%d -> thread %u", c->r[1], c->r[2], c->r[3],
                prio, int32_t(c->r[4]), t->id);
        c->r[1] = add_handle(t);
        return RESULT_OK;
    }
    case 0x09: exit_current_thread(lk);
    case 0x0A: {
        int64_t ns = s64(c->r[0], c->r[1]);
        if (ns <= 0) {
            yield(lk);
        } else {
            Thread *t = current_thread();
            t->wait_id = k().next_wait_id++;
            arm_wait_timeout(t, ns);
            block_current(lk);
        }
        return RESULT_OK;
    }
    case 0x0B: {
        std::shared_ptr<Thread> t = get<Thread>(c->r[1]);
        if (!t) return RESULT_INVALID_HANDLE;
        c->r[1] = uint32_t(t->priority);
        return RESULT_OK;
    }
    case 0x0C: {
        std::shared_ptr<Thread> t = get<Thread>(c->r[0]);
        if (!t) return RESULT_INVALID_HANDLE;
        t->priority = int32_t(c->r[1]);
        return RESULT_OK;
    }
    case 0x13: {
        std::shared_ptr<Mutex> m = std::make_shared<Mutex>();
        if (c->r[1]) m->acquire(current_thread());
        c->r[1] = add_handle(m);
        return RESULT_OK;
    }
    case 0x14: {
        std::shared_ptr<Mutex> m = get<Mutex>(c->r[0]);
        if (!m) return RESULT_INVALID_HANDLE;
        if (m->owner != current_thread()) return RESULT_NOT_AUTHORIZED;
        if (--m->lock_count == 0) {
            m->owner = nullptr;
            m->wake_waiters();
        }
        return RESULT_OK;
    }
    case 0x15: {
        c->r[1] = add_handle(std::make_shared<Semaphore>(int32_t(c->r[1]), int32_t(c->r[2])));
        return RESULT_OK;
    }
    case 0x16: {
        std::shared_ptr<Semaphore> s = get<Semaphore>(c->r[1]);
        if (!s) return RESULT_INVALID_HANDLE;
        c->r[1] = uint32_t(s->count);
        s->count = std::min(s->max, s->count + int32_t(c->r[2]));
        s->wake_waiters();
        return RESULT_OK;
    }
    case 0x17: {
        c->r[1] = add_handle(std::make_shared<Event>(c->r[1], std::string("guest")));
        return RESULT_OK;
    }
    case 0x18: {
        std::shared_ptr<Event> e = get<Event>(c->r[0]);
        if (!e) return RESULT_INVALID_HANDLE;
        e->signal();
        return RESULT_OK;
    }
    case 0x19: {
        std::shared_ptr<Event> e = get<Event>(c->r[0]);
        if (!e) return RESULT_INVALID_HANDLE;
        e->clear();
        return RESULT_OK;
    }
    case 0x1A: {
        c->r[1] = add_handle(std::make_shared<Timer>(c->r[1]));
        return RESULT_OK;
    }
    case 0x1B: {
        std::shared_ptr<Timer> t = get<Timer>(c->r[0]);
        if (!t) return RESULT_INVALID_HANDLE;
        int64_t initial = s64(c->r[2], c->r[3]), interval = s64(c->r[1], c->r[4]);
        t->interval_ns = uint64_t(std::max<int64_t>(interval, 0));
        uint64_t gen = ++t->generation;
        std::weak_ptr<Timer> weak = t;
        // dispara e se reagenda a cada intervalo; guarda a si mesmo (ciclo de shared_ptr, como no Clockwork)
        std::shared_ptr<std::function<void()> > tick = std::make_shared<std::function<void()> >();
        { TimerTick tt; tt.weak = weak; tt.gen = gen; tt.tick = tick; *tick = std::function<void()>(tt); }
        schedule_timer(uint64_t(std::max<int64_t>(initial, 0)), *tick);
        return RESULT_OK;
    }
    case 0x1C: {
        std::shared_ptr<Timer> t = get<Timer>(c->r[0]);
        if (!t) return RESULT_INVALID_HANDLE;
        t->generation++;
        return RESULT_OK;
    }
    case 0x1D: {
        std::shared_ptr<Timer> t = get<Timer>(c->r[0]);
        if (!t) return RESULT_INVALID_HANDLE;
        t->signaled = false;
        return RESULT_OK;
    }
    case 0x1E: {
        std::shared_ptr<SharedMemory> sm = std::make_shared<SharedMemory>();
        sm->address = c->r[1];
        sm->size = c->r[2];
        sm->mapped = true;
        sm->name = "guest";
        c->r[1] = add_handle(sm);
        return RESULT_OK;
    }
    case 0x1F: {
        std::shared_ptr<SharedMemory> sm = get<SharedMemory>(c->r[0]);
        if (!sm) return RESULT_INVALID_HANDLE;
        uint32_t at = c->r[1];
        if (sm->mapped) {
            if (at && at != sm->address)
                fatal("MapMemoryBlock de %s em %08x, mas ja esta em %08x", sm->name.c_str(), at, sm->address);
        } else {
            if (!at) {
                at = k().next_shared;
                k().next_shared += uint32_t(mem::page_up(sm->size));
            }
            uint32_t bytes = uint32_t(mem::page_up(sm->size));
            mem::commit(at, bytes);
            Region r;
            r.size = bytes, r.perm = c->r[2], r.state = 6;
            k().regions[at] = r;
            sm->address = at;
            sm->mapped = true;
        }
        LOG_SVC("MapMemoryBlock %s em %08x+%08x", sm->name.c_str(), sm->address, sm->size);
        return RESULT_OK;
    }
    case 0x20: return RESULT_OK;
    case 0x21: {
        c->r[1] = add_handle(std::make_shared<AddressArbiter>());
        return RESULT_OK;
    }
    case 0x22: return arbitrate(lk, c);
    case 0x23: return close_handle(c->r[0]) ? RESULT_OK : RESULT_INVALID_HANDLE;
    case 0x24: return wait_sync1(lk, c);
    case 0x25: return wait_sync_n(lk, c);
    case 0x27: {
        std::shared_ptr<Object> obj = get_handle(c->r[1]);
        if (!obj) return RESULT_INVALID_HANDLE;
        c->r[1] = add_handle(obj);
        return RESULT_OK;
    }
    case 0x28: {
        uint64_t t = ticks();
        c->r[0] = uint32_t(t);
        c->r[1] = uint32_t(t >> 32);
        return c->r[0];
    }
    case 0x2A:
        LOG_SVC("GetSystemInfo tipo %u param %u", c->r[1], c->r[2]);
        c->r[1] = 0;
        c->r[2] = 0;
        return RESULT_OK;
    case 0x2B: {
        uint32_t type = c->r[2];
        uint64_t value = 0;
        if (type == 20) value = 0x20000000u - mem::LINEAR_BASE;
        c->r[1] = uint32_t(value);
        c->r[2] = uint32_t(value >> 32);
        return RESULT_OK;
    }
    case 0x2D: {
        std::string name = read_cstring(c->r[1], 12);
        std::shared_ptr<hle::Service> service = hle::find_port(name);
        if (!service) fatal("ConnectToPort(\"%s\"): porta desconhecida", name.c_str());
        c->r[1] = add_handle(std::make_shared<Session>(service));
        LOG_SVC("ConnectToPort(\"%s\")", name.c_str());
        return RESULT_OK;
    }
    case 0x32: {
        std::shared_ptr<Session> s = get<Session>(c->r[0]);
        if (!s) return RESULT_INVALID_HANDLE;
        hle::handle_request(lk, c, *s->service);
        return RESULT_OK;
    }
    case 0x35: c->r[1] = 1; return RESULT_OK;
    case 0x37: {
        std::shared_ptr<Thread> t = get<Thread>(c->r[1]);
        if (!t) return RESULT_INVALID_HANDLE;
        c->r[1] = t->id;
        return RESULT_OK;
    }
    case 0x38: {
        c->r[1] = add_handle(std::make_shared<ResourceLimit>());
        return RESULT_OK;
    }
    case 0x39: return resource_limit_values(c, false);
    case 0x3A: return resource_limit_values(c, true);
    case 0x3C: fatal("o jogo chamou svcBreak(%u) em %08x (lr=%08x)", c->r[0], addr, c->r[14]);
    case 0x3D: {
        std::string s;
        for (uint32_t i = 0; i < c->r[1] && i < 512; i++) s.push_back(char(mem::read8(c->r[0] + i)));
        LOG("[jogo] %s", s.c_str());
        return RESULT_OK;
    }
    default:
        fatal("svc 0x%02x nao implementada em %08x (r0=%08x r1=%08x r2=%08x r3=%08x lr=%08x)", svc, addr, c->r[0],
              c->r[1], c->r[2], c->r[3], c->r[14]);
    }
}

}  // namespace
}  // namespace kernel

namespace watchdog {
extern volatile LONG svc_count;
}

extern "C" void recomp_svc(Ctx *ctx, uint32_t imm, uint32_t addr) {
    InterlockedIncrement(&watchdog::svc_count);
    diag::set("svc: esperando a trava do kernel", imm);
    os::Lock lk(kernel::k().lock);
    diag::set("svc", imm);
    if (kernel::quiet_pending) kernel::quiet_point();  // NSMB2-16: o jogo esta parado aqui
    kernel::Thread *t = kernel::current_thread();
    if (t && t->run_since) {
        uint64_t burst = os::now_ns() - t->run_since;
        t->burst_sum += burst, t->svc_n++;
        if (burst > t->burst_max) t->burst_max = burst, t->burst_from = t->last_svc_addr, t->burst_to = addr;
    }
    if (t) {
        t->last_svc = imm;
        t->last_svc_addr = addr;
        t->last_svc_lr = ctx->r[14];
    }
    uint32_t r = kernel::dispatch(lk, ctx, imm, addr);
    ctx->r[0] = r;
    LOG_SVC("svc %02x em %08x -> %08x", imm, addr, r);
    if (kernel::quiet_pending) kernel::quiet_point();
    kernel::maybe_preempt(lk);
    if (t) t->run_since = os::now_ns();
    diag::set("codigo do jogo", addr);
}
