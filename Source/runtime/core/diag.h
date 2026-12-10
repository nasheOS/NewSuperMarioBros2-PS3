#pragma once
// Marcas de diagnostico por thread do host: cada thread diz onde esta (SVC, comando da GPU, sombreamento, espera de
// faixas, fila cheia, callback de timer). O vigia grava todas quando o jogo para, e aponta qual thread e dona da trava
// do kernel. Custo: um TlsGetValue e duas escritas por marca.
#include "base.h"

namespace diag {

void init();                                    // antes de criar threads (main)
void register_thread(const char *name);         // no inicio de cada thread
void set(const char *where, uint32_t arg = 0);  // ultima marca desta thread
#if defined(_PS3)
void dump(const void *kernel_lock);
#else
void dump(const CRITICAL_SECTION *kernel_lock); // grava no log todas as threads e a dona da trava
#endif
// leitura sem trava para o perfil por amostragem (core/profiler.cpp)
int slot_count();
const char *slot_name(int i);
const char *slot_where(int i);

}  // namespace diag
