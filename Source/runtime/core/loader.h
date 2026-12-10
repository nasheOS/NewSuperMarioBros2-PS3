#pragma once
#include "base.h"

struct GameImage {
    std::string title;
    uint32_t entry;
    uint32_t data_end;  // fim do .data; o .bss vem depois
    uint32_t bss_size;
    uint32_t stack_size;
    int main_priority;
    GameImage() : entry(0), data_end(0), bss_size(0), stack_size(0), main_priority(0x30) {}
};

// copia o codigo do jogo (do dump) para a memoria do convidado e zera o .bss
GameImage load_game();
