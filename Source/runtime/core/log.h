#pragma once
// Log em buffer gravado por uma thread propria (licoes LM360-26, SOTC-5, SOTC-10 da base): nenhuma thread do jogo
// toca em arquivo. Erros fatais gravam na hora.
#include "base.h"

void log_init(const char *path);
void log_printf(const char *fmt, ...);
void log_flush();
NORETURN void fatal(const char *fmt, ...);
// chamado pelo fatal para o frontend mostrar o erro (Xbox: tela vermelha; PC: mensagem)
extern void (*fatal_hook)(const char *message);

// excecao nao tratada numa thread (Xbox: sem isso o console congela sem deixar rastro). O main instala o relatorio.
extern void (*crash_hook)(EXCEPTION_POINTERS *info, const char *where);
LONG crash_filter(EXCEPTION_POINTERS *info, const char *where);

// rastros opcionais (NSMB2_TRACE=svc,ipc,gpu,dsp no PC; game:\nsmb2_trace.txt no Xbox)
extern bool log_svc, log_ipc, log_gpu, log_dsp;
void log_trace_config(const char *list);

#define LOG(...) log_printf(__VA_ARGS__)
#define LOG_SVC(...) do { if (log_svc) log_printf("[svc] " __VA_ARGS__); } while (0)
#define LOG_IPC(...) do { if (log_ipc) log_printf("[ipc] " __VA_ARGS__); } while (0)
#define LOG_GPU(...) do { if (log_gpu) log_printf("[gpu] " __VA_ARGS__); } while (0)
#define LOG_DSP(...) do { if (log_dsp) log_printf("[dsp] " __VA_ARGS__); } while (0)
