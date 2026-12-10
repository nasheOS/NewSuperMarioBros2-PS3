#pragma once
// HLE do kernel do 3DS para um processo. Portado de runtime/src/kernel/kernel.h do Clockwork (MIT, (c) 2026
// watchmakerers) para o C++ do VS2010 e a API Win32 comum ao PC e ao Xbox 360.
//
// Cada thread do jogo e uma thread do host, mas so a "atual" executa codigo do jogo; a troca acontece nas SVCs,
// como no nucleo de aplicacao do 3DS (a "vez unica" do JSRF na base). O estado do kernel fica sob uma trava, presa
// so durante SVCs e eventos do host (timers, interrupcoes de servicos), nunca enquanto o codigo do jogo roda.
#include "../core/base.h"
#include "../core/loader.h"
#include "../core/os.h"
#include "../include/recomp.h"

namespace hle {
struct Service;
}

namespace kernel {

typedef uint32_t Handle;
const Handle CURRENT_THREAD = 0xFFFF8000;
const Handle CURRENT_PROCESS = 0xFFFF8001;

const uint32_t RESULT_OK = 0;
const uint32_t RESULT_TIMEOUT = 0x09401BFE;
const uint32_t RESULT_INVALID_HANDLE = 0xD8E007F7;
const uint32_t RESULT_INVALID_COMBINATION = 0xE0E01BEE;
const uint32_t RESULT_OUT_OF_MEMORY = 0xD86007F3;
const uint32_t RESULT_NOT_FOUND = 0xD88007FA;
const uint32_t RESULT_NOT_AUTHORIZED = 0xD9001BEA;

const uint64_t TICKS_PER_SECOND = 268111856;  // relogio do ARM11

uint64_t ns_to_ticks(uint64_t ns);
uint64_t ticks_to_ns(uint64_t t);
uint64_t ticks();

struct Thread;

struct Object : std::enable_shared_from_this<Object> {
    virtual ~Object() {}
    virtual const char *type_name() const = 0;
};

struct WaitObject : Object {
    std::vector<Thread *> waiters;
    virtual bool should_wait(const Thread *t) const = 0;
    virtual void acquire(Thread *t) = 0;
    void wake_waiters();  // com a trava do kernel
};

enum ResetType { RESET_ONESHOT = 0, RESET_STICKY = 1, RESET_PULSE = 2 };

struct Event : WaitObject {
    uint32_t reset;
    bool signaled;
    std::string name;
    Event(uint32_t r, const std::string &n) : reset(r), signaled(false), name(n) {}
    const char *type_name() const override { return "Event"; }
    bool should_wait(const Thread *) const override { return !signaled; }
    void acquire(Thread *) override {
        if (reset == RESET_ONESHOT) signaled = false;
    }
    void signal();
    void clear() { signaled = false; }
};

struct Mutex : WaitObject {
    Thread *owner;
    uint32_t lock_count;
    Mutex() : owner(nullptr), lock_count(0) {}
    const char *type_name() const override { return "Mutex"; }
    bool should_wait(const Thread *t) const override { return owner && owner != t; }
    void acquire(Thread *t) override;
};

struct Semaphore : WaitObject {
    int32_t count, max;
    Semaphore(int32_t c, int32_t m) : count(c), max(m) {}
    const char *type_name() const override { return "Semaphore"; }
    bool should_wait(const Thread *) const override { return count <= 0; }
    void acquire(Thread *) override { count--; }
};

struct Timer : WaitObject {
    uint32_t reset;
    bool signaled;
    uint64_t interval_ns;
    uint64_t generation;
    explicit Timer(uint32_t r) : reset(r), signaled(false), interval_ns(0), generation(0) {}
    const char *type_name() const override { return "Timer"; }
    bool should_wait(const Thread *) const override { return !signaled; }
    void acquire(Thread *) override {
        if (reset == RESET_ONESHOT) signaled = false;
    }
    void fire();
};

struct AddressArbiter : Object {
    const char *type_name() const override { return "AddressArbiter"; }
};
struct ResourceLimit : Object {
    const char *type_name() const override { return "ResourceLimit"; }
};

// bloco de memoria compartilhado entre o jogo e um servico (ou criado pelo jogo)
struct SharedMemory : Object {
    uint32_t address, size;
    bool mapped;
    std::string name;
    SharedMemory() : address(0), size(0), mapped(false) {}
    const char *type_name() const override { return "SharedMemory"; }
};

struct Session : Object {
    std::shared_ptr<hle::Service> service;
    explicit Session(const std::shared_ptr<hle::Service> &s) : service(s) {}
    const char *type_name() const override { return "Session"; }
};

enum ThreadState { T_READY, T_RUNNING, T_WAITING, T_DEAD };

struct Thread : WaitObject {
    Ctx ctx;
    uint32_t id;
    int32_t priority;
    uint32_t entry;
    int state;
    os::Event wake;  // sinalizado quando a thread vira a atual
    std::vector<std::shared_ptr<WaitObject> > wait_objects;
    bool wait_all;
    uint64_t wait_id;
    uint32_t wait_result;
    int32_t wait_index;
    uint32_t arbiter_addr;
    AddressArbiter *arbiter;
    uint32_t last_svc, last_svc_addr, last_svc_lr;
    std::vector<std::weak_ptr<Mutex> > held;
    // medida de quanto a thread roda codigo do jogo entre duas SVCs (so ha troca de thread nas SVCs)
    uint64_t run_since, burst_sum, burst_max;
    uint32_t burst_from, burst_to, svc_n;

    Thread()
        : id(0), priority(0), entry(0), state(T_READY), wait_all(false), wait_id(0), wait_result(RESULT_OK),
          wait_index(-1), arbiter_addr(0), arbiter(nullptr), last_svc(0), last_svc_addr(0), last_svc_lr(0), run_since(0),
          burst_sum(0), burst_max(0), burst_from(0), burst_to(0), svc_n(0) {
        memset(&ctx, 0, sizeof(ctx));
    }
    const char *type_name() const override { return "Thread"; }
    bool should_wait(const Thread *) const override { return state != T_DEAD; }
    void acquire(Thread *) override {}
};

struct Region {
    uint32_t size, perm, state;
};

struct Kernel {
    os::Mutex lock;
    Thread *current;
    std::vector<std::shared_ptr<Thread> > threads;
    std::map<Handle, std::shared_ptr<Object> > handles;
    Handle next_handle;
    uint32_t next_thread_id;
    uint64_t next_wait_id;
    uint32_t heap_size;
    uint32_t next_shared;
    uint32_t linear_used;
    std::map<uint32_t, Region> regions;
    std::multimap<uint64_t, std::function<void()> > timers;
    os::Event timer_wake;
    Kernel()
        : current(nullptr), next_handle(0x00010000), next_thread_id(1), next_wait_id(1), heap_size(0),
          next_shared(0x10000000), linear_used(0) {}
};

Kernel &k();

void init(const GameImage &game);
// comeca a thread principal do jogo (numa thread do host propria) e volta
void start(const GameImage &game);

// ---- para SVCs e servicos (com a trava do kernel) ----
Handle add_handle(const std::shared_ptr<Object> &obj);
std::shared_ptr<Object> get_handle(Handle h);
template <typename T> std::shared_ptr<T> get(Handle h) { return std::dynamic_pointer_cast<T>(get_handle(h)); }
bool close_handle(Handle h);

Thread *current_thread();
// hardware thread das threads do jogo no Xbox (-1 no PC)
int guest_hw_thread();
// tempo gasto em callbacks da thread dos timers (com a trava do kernel); o relatorio zera
struct TimerCost {
    uint64_t ns, max;
    uint32_t n;
    void add(uint64_t t) {
        ns += t, n++;
        if (t > max) max = t;
    }
};
extern TimerCost cost_timers, cost_audio, cost_vblank;
void report_timers(double seconds);
extern volatile uint32_t running_guest;  // id da thread do jogo com a vez (0 = nenhuma); lido sem trava pelo perfil
void make_ready(Thread *t);
void block_current(os::Lock &lk);
void maybe_preempt(os::Lock &lk);
void release_cpu();
void reacquire_cpu(os::Lock &lk, Thread *t);
void yield(os::Lock &lk);
void arm_wait_timeout(Thread *t, int64_t ns);
void schedule_timer(uint64_t ns, const std::function<void()> &fn);
void schedule_periodic(uint64_t ns, const std::function<void()> &fn);
void dump_threads();
// historico das operacoes de ArbitrateAddress (NSMB2-15): grava, e lista as do endereco quando a trava gira
void note_arbiter(uint32_t addr, uint32_t type, int32_t value, uint32_t thread, int32_t before, uint32_t woken);
void dump_arbiter(uint32_t addr);
bool selftest_lock_spin();  // o conserto do estado 0 da trava, sem threads (no inicio)
// NSMB2-16: trabalho do host que precisa do jogo parado (nenhum codigo do jogo rodando ao mesmo tempo), como o DSP
// ler e gravar a RAM compartilhada entre dois quadros. O codigo do jogo roda SEM a trava do kernel (so as SVCs a
// pegam), entao a trava sozinha nao basta: fn roda com a trava, na hora se nenhuma thread do jogo tem a vez, senao
// na proxima SVC da thread que tem a vez (quiet_point). Bloqueia ate fn terminar. Um pedido por vez.
void run_quiet(void (*fn)(void *), void *arg);
// NSMB2-24: como run_quiet, mas sem esperar (com a trava do kernel presa): fn roda na hora se nenhuma thread do jogo
// tem a vez, senao no proximo quiet_point, antes de o jogo voltar a rodar codigo. Para gravar na memoria que o jogo
// altera com ldrex/strex (fila de interrupcoes do GSP): o strex recompilado sempre "consegue" e apagaria a gravacao
void defer_quiet(void (*fn)(void *), void *arg);
extern uint32_t deferred_now, deferred_at_svc;  // o relatorio zera
bool selftest_snd_queue_guard();  // a defesa da fila de som do nn::snd (NSMB2-16), no inicio
extern uint32_t snd_queue_repairs;  // quantas vezes a fila de som foi consertada
void quiet_point();  // chamado por recomp_svc com a trava presa
extern volatile long quiet_pending;
struct QuietStats {
    uint32_t now, at_svc;  // feitos na hora / numa SVC
    uint64_t wait_ns, wait_max;  // espera do pedido ate rodar
};
extern QuietStats quiet_stats;  // o relatorio zera
// tempo de codigo do jogo por thread desde o ultimo relatorio (maior trecho sem SVC e total); zera as medidas
void report_bursts(double seconds);

std::shared_ptr<Thread> create_thread(uint32_t entry, uint32_t arg, uint32_t stack_top, int32_t priority);
NORETURN void exit_current_thread(os::Lock &lk);

}  // namespace kernel

RecompFn recomp_lookup(uint32_t addr);
