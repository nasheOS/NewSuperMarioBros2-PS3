#include "mem.h"
#include "log.h"
#if defined(_PS3)
#include <sys/memory.h>  // SDK 475: sys_mmapper_* estan en sys/memory.h (no existe sys/mmapper.h)
#endif

uint8_t *recomp_mem = nullptr;
#if defined(_PS3)
uint8_t *recomp_mem_chunks[8] = {0};
uint32_t recomp_chunk_shift = 29;  // 512 MiB en un trozo; se baja si LV2 no alcanza (80010010)
#endif

namespace mem {

namespace {
std::vector<uint32_t> g_committed;  // um bit por pagina de 4 KB
#if defined(_XBOX) || defined(_PS3)
const uint32_t COMMIT_GRAIN = 0x10000;  // LV2 mmapper/Xbox commit granularity
#else
const uint32_t COMMIT_GRAIN = PAGE;
#endif
#if defined(_PS3)
const uint32_t MAPPER_PAGES = uint32_t(SPACE / COMMIT_GRAIN);
sys_memory_t *g_page_memory = nullptr;
sys_addr_t g_reserved_base = 0;
#endif

void set_bits(uint32_t addr, uint32_t size, bool on) {
    for (uint64_t a = addr; a < uint64_t(addr) + size; a += PAGE) {
        uint32_t page = uint32_t(a / PAGE);
        if (on) g_committed[page >> 5] |= 1u << (page & 31);
        else g_committed[page >> 5] &= ~(1u << (page & 31));
    }
}
}  // namespace

void init() {
    static bool s_inited = false;
    if (s_inited) return;  // PS3 lo llama temprano desde main(); el resto es no-op
    s_inited = true;
#if defined(_PS3)
    g_page_memory = new sys_memory_t[MAPPER_PAGES];
    memset(g_page_memory, 0xFF, sizeof(sys_memory_t) * MAPPER_PAGES);
    {
        sys_memory_info_t mi;
        memset(&mi, 0, sizeof(mi));
        if (sys_memory_get_user_memory_size(&mi) == CELL_OK)
            LOG("mem: user_mem total=%uKB free=%uKB", unsigned(mi.total_user_memory >> 10), unsigned(mi.available_user_memory >> 10));
    }
    // La reserva contigua de 512 MiB puede fallar con 80010010 (ENOMEM) segun el
    // estado del pool de VA de LV2: probar en trozos decrecientes (512/256/128/64 MiB)
    // y variantes de flags/alineacion (se loguea cada intento).
    {
        static const uint32_t sizes[4] = {0x20000000u, 0x10000000u, 0x08000000u, 0x04000000u};
        static const uint64_t flagsets[3] = {SYS_MEMORY_PAGE_SIZE_64K, SYS_MEMORY_PAGE_SIZE_64K, 0};
        static const uint32_t aligns[3] = {COMMIT_GRAIN, 0, 0};
        bool ok = false;
        for (int t = 0; t < 4 && !ok; t++) {
            uint32_t chunk = sizes[t];
            uint32_t n = uint32_t(SPACE / chunk);
            uint32_t shift = 0;
            while ((1u << shift) < chunk) shift++;
            for (int v = 0; v < 3 && !ok; v++) {
                ok = true;
                for (uint32_t i = 0; i < n; i++) {
                    sys_addr_t base = 0;
                    int rc = sys_mmapper_allocate_address((size_t)chunk, flagsets[v], (size_t)aligns[v], &base);
                    if (rc != CELL_OK) {
                        LOG("mem: allocAddr %uMiB chunk%u flags=%llx align=%x falhou (%08x)", unsigned(chunk >> 20), i,
                            (unsigned long long)flagsets[v], (unsigned)aligns[v], (unsigned)rc);
                        for (uint32_t j = 0; j < i; j++) sys_mmapper_free_address((sys_addr_t)(uintptr_t)recomp_mem_chunks[j]);
                        ok = false;
                        break;
                    }
                    recomp_mem_chunks[i] = (uint8_t *)(uintptr_t)base;
                }
                if (ok) {
                    recomp_chunk_shift = shift;
                    recomp_mem = recomp_mem_chunks[0];
                    g_reserved_base = (sys_addr_t)(uintptr_t)recomp_mem;
                    LOG("mem: VA reservada en %u chunks de %u MiB (flags=%llx align=%x)", n, unsigned(chunk >> 20),
                        (unsigned long long)flagsets[v], (unsigned)aligns[v]);
                }
            }
        }
        if (!ok) fatal("mem: sys_mmapper_allocate_address falhou em todos os tamanhos (80010010?)");
    }
#elif defined(_XBOX)
    void *p = VirtualAlloc(NULL, (SIZE_T)SPACE, MEM_RESERVE | MEM_TOP_DOWN | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (!p) p = VirtualAlloc(NULL, (SIZE_T)SPACE, MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE);
    if (!p) fatal("nao foi possivel reservar %u MB para a memoria do convidado", unsigned(SPACE >> 20));
    recomp_mem = (uint8_t *)p;
#else
    void *p = VirtualAlloc(NULL, (SIZE_T)SPACE, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) fatal("nao foi possivel reservar %u MB para a memoria do convidado", unsigned(SPACE >> 20));
    recomp_mem = (uint8_t *)p;
#endif
    g_committed.assign(size_t(SPACE / PAGE / 32), 0);
    LOG("mem: janela do convidado em %p (%u MB)", recomp_mem, unsigned(SPACE >> 20));
}

void commit(uint32_t addr, uint32_t size) {
    if (!size) return;
    if (uint64_t(addr) + size > SPACE) fatal("mem: regiao %08x+%08x fora da janela", addr, size);
    static int s_big_commits = 0;
    bool trace = false;
#if defined(_PS3)
    trace = size >= 0x100000 && s_big_commits < 2;
    if (trace) s_big_commits++;
#endif
    if (size >= 0x100000) LOG("mem: commit %08x+%08x comecando...", addr, size);
    uint32_t start = addr & ~(COMMIT_GRAIN - 1);
    uint64_t end = (uint64_t(addr) + size + COMMIT_GRAIN - 1) & ~uint64_t(COMMIT_GRAIN - 1);
    // confirma so o que ainda nao foi (no Xbox as paginas de 64 KB nao podem ser confirmadas duas vezes por partes)
    for (uint64_t a = start; a < end; a += COMMIT_GRAIN) {
        if (is_committed(uint32_t(a))) continue;
#if defined(_PS3)
        {
            uint32_t page_index = uint32_t(a / COMMIT_GRAIN);
            sys_memory_t id = 0;
            if (trace) LOG("mem: pagina %08x allocate_memory...", uint32_t(a));
            int rc = sys_mmapper_allocate_memory(COMMIT_GRAIN, SYS_MEMORY_PAGE_SIZE_64K, &id);
            if (trace) LOG("mem: pagina %08x allocate rc=%08x id=%u", uint32_t(a), (unsigned)rc, (unsigned)id);
            if (rc != CELL_OK) fatal("mem: allocate_memory 64K falhou em %08x (%08x)", uint32_t(a), (unsigned)rc);
            if (trace) LOG("mem: pagina %08x map_memory en %p...", uint32_t(a), (void *)recomp_gptr(uint32_t(a)));
            rc = sys_mmapper_map_memory((sys_addr_t)(uintptr_t)recomp_gptr(uint32_t(a)), id, SYS_MEMORY_ACCESS_RIGHT_ANY);  // 475: no existe _RW
            if (trace) LOG("mem: pagina %08x map rc=%08x", uint32_t(a), (unsigned)rc);
            if (rc != CELL_OK) {
                sys_mmapper_free_memory(id);
                fatal("mem: map_memory falhou em %08x (%08x)", uint32_t(a), (unsigned)rc);
            }
            g_page_memory[page_index] = id;
            if (trace) LOG("mem: pagina %08x memset...", uint32_t(a));
        }
#elif defined(_XBOX)
        DWORD flags = MEM_COMMIT | MEM_LARGE_PAGES;
        if (!VirtualAlloc(recomp_mem + a, COMMIT_GRAIN, flags, PAGE_READWRITE))
            fatal("mem: nao foi possivel confirmar %08x (%u)", uint32_t(a), unsigned(GetLastError()));
#else
        if (!VirtualAlloc(recomp_mem + a, COMMIT_GRAIN, MEM_COMMIT, PAGE_READWRITE))
            fatal("mem: nao foi possivel confirmar %08x (%u)", uint32_t(a), unsigned(GetLastError()));
#endif
        memset(recomp_gptr(uint32_t(a)), 0, COMMIT_GRAIN);
        set_bits(uint32_t(a), COMMIT_GRAIN, true);
    }
    if (trace) LOG("mem: commit %08x+%08x ok", addr, size);
}

void decommit(uint32_t addr, uint32_t size) {
    if (!size) return;
    // The emulated 3DS decommit operation zeroes pages but retains their host mappings.
    for (uint64_t a = addr; a < uint64_t(addr) + size; a += PAGE)
        if (is_committed(uint32_t(a))) memset(recomp_gptr(uint32_t(a)), 0, PAGE);
}

bool is_committed(uint32_t addr) {
    if (uint64_t(addr) >= SPACE) return false;
    uint32_t page = addr / PAGE;
    return (g_committed[page >> 5] >> (page & 31)) & 1;
}

bool guest_address(const void *host, uint32_t *out) {
    const uint8_t *p = (const uint8_t *)host;
#if defined(_PS3)
    for (uint32_t i = 0; i < 8; i++) {
        const uint8_t *b = recomp_mem_chunks[i];
        if (!b) continue;
        uint32_t chunk = 1u << recomp_chunk_shift;
        if (p >= b && uint64_t(p - b) < chunk) {
            *out = (i << recomp_chunk_shift) + uint32_t(p - b);
            return true;
        }
    }
    return false;
#else
    if (p < recomp_mem || uint64_t(p - recomp_mem) >= SPACE) return false;
    *out = uint32_t(p - recomp_mem);
    return true;
#endif
}

}  // namespace mem
