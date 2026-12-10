#include "log.h"
#include "os.h"
#include <stdio.h>
#include <string.h>

void (*fatal_hook)(const char *) = nullptr;
void (*crash_hook)(EXCEPTION_POINTERS *, const char *) = nullptr;
bool log_svc = false, log_ipc = false, log_gpu = false, log_dsp = false;
namespace { FILE *g_log = nullptr; os::Mutex *g_lock = nullptr; bool g_ready = false; }
void log_init(const char *path) {
    if (g_lock) return;
    g_lock = new os::Mutex;
    g_log = fopen(path ? path : "/dev_hdd0/tmp/nsmb2.log", "wb");
    g_ready = true;
}
void log_printf(const char *fmt, ...) {
    char line[1024]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 3, fmt, ap); va_end(ap);
    if (n < 0) n = 0; if (n > (int)sizeof(line) - 3) n = (int)sizeof(line) - 3;
    line[n++] = '\r'; line[n++] = '\n';
    if (!g_ready || !g_lock) { fwrite(line, 1, n, stderr); return; }
    os::Lock lk(*g_lock);
    if (g_log) { fwrite(line, 1, n, g_log); fflush(g_log); }
    fwrite(line, 1, n, stderr);
}
void log_flush() { if (g_log) fflush(g_log); }
void log_trace_config(const char *s) {
    if (!s) return;
    log_svc = strstr(s, "svc") != 0; log_ipc = strstr(s, "ipc") != 0;
    log_gpu = strstr(s, "gpu") != 0; log_dsp = strstr(s, "dsp") != 0;
}
LONG crash_filter(EXCEPTION_POINTERS *info, const char *where) { (void)info; (void)where; return 0; }
NORETURN void fatal(const char *fmt, ...) {
    char msg[1024]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof(msg), fmt, ap); va_end(ap);
    log_printf("[FATAL] %s", msg); log_flush(); if (fatal_hook) fatal_hook(msg);
    for (;;) os::sleep_ms(1000);
}
