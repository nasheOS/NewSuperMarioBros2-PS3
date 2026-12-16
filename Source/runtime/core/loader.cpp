// Portado de runtime/src/loader.cpp do Clockwork (MIT, (c) 2026 watchmakerers).
#include "loader.h"
#include "dump.h"
#include "log.h"
#include "mem.h"

GameImage load_game() {
    const std::vector<uint8_t> &exh = dump().exheader;
    const std::vector<uint8_t> &code = dump().code;
    GameImage g;
    g.title.assign((const char *)&exh[0], strnlen((const char *)&exh[0], 8));
    uint32_t text_addr = le32(&exh[0x10]);
    uint32_t data_addr = le32(&exh[0x30]), data_size = le32(&exh[0x38]);
    g.entry = text_addr;
    g.stack_size = le32(&exh[0x1C]);
    g.data_end = data_addr + data_size;
    g.bss_size = le32(&exh[0x3C]);
    g.main_priority = exh[0x20F];
    if (text_addr != mem::CODE_BASE) fatal("endereco de codigo inesperado %08x", text_addr);
    uint64_t code_end = mem::page_up(uint64_t(text_addr) + code.size());
    uint64_t bss_end = mem::page_up(uint64_t(g.data_end) + g.bss_size);
    LOG("loader: texto %08x codigo=%u data_end=%08x bss=%08x commit=%08x-%08x", text_addr, unsigned(code.size()),
        g.data_end, g.bss_size, text_addr, uint32_t(std::max(code_end, bss_end)));
    mem::commit(text_addr, uint32_t(std::max(code_end, bss_end) - text_addr));
    LOG("loader: commit ok, copiando codigo...");
    memcpy(mem::ptr(text_addr), &code[0], code.size());
    LOG("loader: codigo copiado, zerando bss...");
    memset(mem::ptr(g.data_end), 0, size_t(bss_end - g.data_end));
    LOG("carregado %s: codigo %08x-%08x, .bss ate %08x, pilha %#x, prioridade %#x", g.title.c_str(), text_addr,
        uint32_t(text_addr + code.size()), uint32_t(g.data_end + g.bss_size), g.stack_size, g.main_priority);
    return g;
}
