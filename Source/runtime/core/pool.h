#pragma once
// Threads do host para trabalho paralelo (sombreamento de vertices, rasterizacao). `run` chama fn(faixa, faixas,
// arg) em todas as faixas (a 0 na thread que chamou) e volta quando todas terminam. So com Win32 (CreateEvent,
// Interlocked*), igual no PC e no Xbox 360; no Xbox cada faixa fica num hardware thread fixo.
#include "base.h"

namespace os {

struct Pool;
// `hw_threads` (pode ser nulo): hardware thread de cada faixa 1..lanes-1 (Xbox)
Pool *make_pool(int lanes, const int *hw_threads, const char *name);
int pool_lanes(const Pool *p);
void pool_run(Pool *p, void (*fn)(int lane, int lanes, void *arg), void *arg);

}  // namespace os
