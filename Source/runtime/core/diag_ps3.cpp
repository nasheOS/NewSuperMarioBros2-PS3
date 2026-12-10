// PS3: diagnostico por thread equivalente al de diag.cpp (Win32 TLS -> __thread de PPU).
// El slot de cada thread PPU se guarda en una variable __thread; sin owner-token de
// CRITICAL_SECTION, dump() lista las marcas sin marcar duena de la trava.
#include "diag.h"
#include "log.h"

namespace diag {

namespace {
struct Slot {
    char name[24];
    const char *volatile where;
    volatile uint32_t arg;
    volatile uint32_t count;
};
Slot g_slots[64];
volatile LONG g_count = 0;
__thread Slot *g_tls_slot = 0;
}  // namespace

void init() {}

void register_thread(const char *name) {
    if (g_tls_slot) {  // ya registrada (run_guarded + entrada de thread): solo renombra
        _snprintf(g_tls_slot->name, sizeof(g_tls_slot->name), "%s", name ? name : "?");
        g_tls_slot->name[sizeof(g_tls_slot->name) - 1] = 0;
        return;
    }
    LONG i = InterlockedIncrement(&g_count) - 1;
    if (i >= 64) return;
    Slot &s = g_slots[i];
    _snprintf(s.name, sizeof(s.name), "%s", name ? name : "?");
    s.name[sizeof(s.name) - 1] = 0;
    s.where = "inicio";
    s.arg = 0;
    s.count = 0;
    g_tls_slot = &s;
}

void set(const char *where, uint32_t arg) {
    if (!g_tls_slot) return;
    g_tls_slot->arg = arg;
    g_tls_slot->where = where;
    g_tls_slot->count++;
}

void dump(const void *kernel_lock) {
    (void)kernel_lock;  // sin OwningThread en LV2: no se marca la duena de la trava
    LONG n = g_count < 64 ? g_count : 64;
    for (LONG i = 0; i < n; i++) {
        const Slot &s = g_slots[i];
        LOG("[vigia] thread PPU \"%s\": %s (%#x), %u marcas", s.name, s.where ? s.where : "?", s.arg, s.count);
    }
}

int slot_count() { return g_count < 64 ? int(g_count) : 64; }
const char *slot_name(int i) { return g_slots[i].name; }
const char *slot_where(int i) { return g_slots[i].where; }

}  // namespace diag
