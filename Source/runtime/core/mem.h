#pragma once
// Memoria do convidado (mapa da aplicacao do 3DS). PC: 4 GiB reservados (como o Clockwork), paginas confirmadas
// sob demanda. Xbox 360: janela de 512 MiB com paginas de 64 KB em qualquer endereco (sonda 0.3 no console:
// reservou em 0x4FFF0000 e confirmou as 5 regioes); enderecos do jogo acima de 0x1FFFFFFF nao existem no 3DS.
#include "base.h"
#include "../include/recomp.h"

namespace mem {

const uint32_t PAGE = 0x1000;

const uint32_t CODE_BASE = 0x00100000;
const uint32_t HEAP_BASE = 0x08000000;
const uint32_t STACK_TOP = 0x10000000;
const uint32_t LINEAR_BASE = 0x14000000;  // heap linear da FCRAM (mapeamento do 3DS antigo)
const uint32_t VRAM_BASE = 0x1F000000;
const uint32_t VRAM_SIZE = 0x00600000;
const uint32_t CONFIG_PAGE = 0x1FF80000;
const uint32_t SHARED_PAGE = 0x1FF81000;
const uint32_t TLS_BASE = 0x1FF82000;  // 0x200 bytes por thread
#if defined(_XBOX) || defined(_PS3)
const uint64_t SPACE = 0x20000000ull;
#else
const uint64_t SPACE = 0x100000000ull;
#endif

void init();
void commit(uint32_t addr, uint32_t size);
void decommit(uint32_t addr, uint32_t size);
bool is_committed(uint32_t addr);

inline uint8_t *ptr(uint32_t a) { return recomp_gptr(a); }
inline uint32_t read32(uint32_t a) { return rd32(a); }
inline uint32_t read16(uint32_t a) { return rd16(a); }
inline uint32_t read8(uint32_t a) { return recomp_gptr(a)[0]; }
inline void write32(uint32_t a, uint32_t v) { wr32(a, v); }
inline void write16(uint32_t a, uint32_t v) { wr16(a, v); }
inline void write8(uint32_t a, uint32_t v) { recomp_gptr(a)[0] = uint8_t(v); }
inline uint64_t read64(uint32_t a) { return uint64_t(read32(a)) | (uint64_t(read32(a + 4)) << 32); }
inline void write64(uint32_t a, uint64_t v) {
    write32(a, uint32_t(v));
    write32(a + 4, uint32_t(v >> 32));
}

bool guest_address(const void *host, uint32_t *out);

inline uint32_t page_down(uint32_t a) { return a & ~(PAGE - 1); }
inline uint64_t page_up(uint64_t a) { return (a + PAGE - 1) & ~uint64_t(PAGE - 1); }

}  // namespace mem
