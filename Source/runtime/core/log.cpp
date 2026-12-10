#include "log.h"

bool log_svc = false, log_ipc = false, log_gpu = false, log_dsp = false;
void (*fatal_hook)(const char *message) = nullptr;
void (*crash_hook)(EXCEPTION_POINTERS *info, const char *where) = nullptr;

namespace {
volatile LONG g_crashed = 0;
}

LONG crash_filter(EXCEPTION_POINTERS *info, const char *where) {
    if (InterlockedExchange(&g_crashed, 1)) {
        for (;;) Sleep(1000);  // outra thread ja esta relatando
    }
    const EXCEPTION_RECORD &r = *info->ExceptionRecord;
    log_printf("[FATAL] excecao %08x na thread \"%s\", endereco %p", (unsigned)r.ExceptionCode, where ? where : "?",
               r.ExceptionAddress);
    if (crash_hook) crash_hook(info, where);
    log_flush();
    char msg[160];
    _snprintf(msg, sizeof(msg), "excecao %08x na thread %s", (unsigned)r.ExceptionCode, where ? where : "?");
    msg[sizeof(msg) - 1] = 0;
    if (fatal_hook) fatal_hook(msg);
    return EXCEPTION_EXECUTE_HANDLER;
}

namespace {
CRITICAL_SECTION g_lock;
char g_buf[2][512 * 1024];
int g_len[2];
int g_cur;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_ready = false;
volatile LONG g_lost = 0;
bool g_echo = false;

void write_raw(const char *p, int n) {
    if (g_file != INVALID_HANDLE_VALUE && n > 0) {
        DWORD w = 0;
        WriteFile(g_file, p, (DWORD)n, &w, NULL);
    }
}

DWORD WINAPI writer(LPVOID) {
    for (;;) {
        Sleep(1000);
        int idx;
        EnterCriticalSection(&g_lock);
        idx = g_cur;
        g_cur ^= 1;
        LeaveCriticalSection(&g_lock);
        write_raw(g_buf[idx], g_len[idx]);
        g_len[idx] = 0;
        // no disco de verdade: o console travado so volta desligando, e o que ficou no cache do sistema se perde
        if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
    }
}
}  // namespace

void log_init(const char *path) {
    InitializeCriticalSection(&g_lock);
    g_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
#if !defined(_XBOX)
    g_echo = getenv("NSMB2_LOG_ECHO") != nullptr;
#endif
    g_ready = true;
    HANDLE t = CreateThread(NULL, 64 * 1024, writer, NULL, CREATE_SUSPENDED, NULL);
#if defined(_XBOX)
    XSetThreadProcessor(t, 1);
#endif
    SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
    ResumeThread(t);
    CloseHandle(t);
}

void log_printf(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\r';
    line[n++] = '\n';
    if (!g_ready) {
        fwrite(line, 1, n, stderr);
        return;
    }
    if (g_echo) fwrite(line, 1, n, stderr);
    EnterCriticalSection(&g_lock);
    int c = g_cur;
    if (g_len[c] + n <= (int)sizeof(g_buf[c])) {
        memcpy(g_buf[c] + g_len[c], line, n);
        g_len[c] += n;
    } else {
        InterlockedIncrement(&g_lost);
    }
    LeaveCriticalSection(&g_lock);
}

void log_flush() {
    if (!g_ready) return;
    EnterCriticalSection(&g_lock);
    int a = g_cur ^ 1, b = g_cur;
    write_raw(g_buf[a], g_len[a]);
    g_len[a] = 0;
    write_raw(g_buf[b], g_len[b]);
    g_len[b] = 0;
    LeaveCriticalSection(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
}

void log_trace_config(const char *list) {
    if (!list) return;
    log_svc = strstr(list, "svc") != nullptr;
    log_ipc = strstr(list, "ipc") != nullptr;
    log_gpu = strstr(list, "gpu") != nullptr;
    log_dsp = strstr(list, "dsp") != nullptr;
}

void fatal(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(msg, sizeof(msg) - 1, fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = 0;
    log_printf("[FATAL] %s", msg);
    log_flush();
#if !defined(_XBOX)
    fprintf(stderr, "[FATAL] %s\n", msg);
#endif
    if (fatal_hook) fatal_hook(msg);
    for (;;) Sleep(1000);
}
