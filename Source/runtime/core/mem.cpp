#include "mem.h"
#include "log.h"
#if defined(_PS3)
#include <sys/memory.h>  // SDK 475: sys_mmapper_* estan en sys/memory.h (no existe sys/mmapper.h)
#endif

uint8_t *recomp_mem = nullptr;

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
#if defined(_PS3)
    g_page_memory = new sys_memory_t[MAPPER_PAGES];
    memset(g_page_memory, 0xFF, sizeof(sys_memory_t) * MAPPER_PAGES);
    int rc = sys_mmapper_allocate_address((size_t)SPACE, SYS_MEMORY_PAGE_SIZE_64K, COMMIT_GRAIN, &g_reserved_base);
    if (rc != CELL_OK) fatal("mem: sys_mmapper_allocate_address falhou (%08x)", (unsigned)rc);
    recomp_mem = (uint8_t *)(uintptr_t)g_reserved_base;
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
    uint32_t start = addr & ~(COMMIT_GRAIN - 1);
    uint64_t end = (uint64_t(addr) + size + COMMIT_GRAIN - 1) & ~uint64_t(COMMIT_GRAIN - 1);
    // confirma so o que ainda nao foi (no Xbox as paginas de 64 KB nao podem ser confirmadas duas vezes por partes)
    for (uint64_t a = start; a < end; a += COMMIT_GRAIN) {
        if (is_committed(uint32_t(a))) continue;
#if defined(_PS3)
        {
            uint32_t page_index = uint32_t(a / COMMIT_GRAIN);
            sys_memory_t id = 0;
            int rc = sys_mmapper_allocate_memory(COMMIT_GRAIN, SYS_MEMORY_PAGE_SIZE_64K, &id);
            if (rc != CELL_OK) fatal("mem: allocate_memory 64K falhou em %08x (%08x)", uint32_t(a), (unsigned)rc);
            rc = sys_mmapper_map_memory(g_reserved_base + (sys_addr_t)a, id, SYS_MEMORY_ACCESS_RIGHT_ANY);  // 475: no existe _RW
            if (rc != CELL_OK) {
                sys_mmapper_free_memory(id);
                fatal("mem: map_memory falhou em %08x (%08x)", uint32_t(a), (unsigned)rc);
            }
            g_page_memory[page_index] = id;
        }
#elif defined(_XBOX)
        DWORD flags = MEM_COMMIT | MEM_LARGE_PAGES;
        if (!VirtualAlloc(recomp_mem + a, COMMIT_GRAIN, flags, PAGE_READWRITE))
            fatal("mem: nao foi possivel confirmar %08x (%u)", uint32_t(a), unsigned(GetLastError()));
#else
        if (!VirtualAlloc(recomp_mem + a, COMMIT_GRAIN, MEM_COMMIT, PAGE_READWRITE))
            fatal("mem: nao foi possivel confirmar %08x (%u)", uint32_t(a), unsigned(GetLastError()));
#endif
        memset(recomp_mem + a, 0, COMMIT_GRAIN);
        set_bits(uint32_t(a), COMMIT_GRAIN, true);
    }
}

void decommit(uint32_t addr, uint32_t size) {
    if (!size) return;
    // The emulated 3DS decommit operation zeroes pages but retains their host mappings.
    for (uint64_t a = addr; a < uint64_t(addr) + size; a += PAGE)
        if (is_committed(uint32_t(a))) memset(recomp_mem + a, 0, PAGE);
}

bool is_committed(uint32_t addr) {
    if (uint64_t(addr) >= SPACE) return false;
    uint32_t page = addr / PAGE;
    return (g_committed[page >> 5] >> (page & 31)) & 1;
}

bool guest_address(const void *host, uint32_t *out) {
    const uint8_t *p = (const uint8_t *)host;
    if (p < recomp_mem || uint64_t(p - recomp_mem) >= SPACE) return false;
    *out = uint32_t(p - recomp_mem);
    return true;
}

}  // namespace mem
