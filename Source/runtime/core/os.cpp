#include "diag.h"
#include "os.h"
#include "log.h"

namespace os {

namespace {
struct ThreadStart {
    void (*fn)(void *);
    void *arg;
    char name[32];
};
DWORD WINAPI thread_entry(LPVOID p) {
    ThreadStart s = *(ThreadStart *)p;
    delete (ThreadStart *)p;
    diag::register_thread(s.name);
    run_guarded(s.fn, s.arg, s.name);
    return 0;
}
LARGE_INTEGER g_qpf;
bool g_qpf_ready = false;
}  // namespace

void run_guarded(void (*fn)(void *), void *arg, const char *name) {
#if defined(_XBOX)
    __try {
        fn(arg);
    } __except (crash_filter(GetExceptionInformation(), name)) {
        for (;;) Sleep(1000);
    }
#else
    (void)name;
    fn(arg);  // no PC o filtro global do main relata
#endif
}

void start_thread(void (*fn)(void *), void *arg, uint32_t stack_bytes, int hw_thread, int priority, const char *name) {
    ThreadStart *s = new ThreadStart;
    s->fn = fn;
    s->arg = arg;
    _snprintf(s->name, sizeof(s->name), "%s", name ? name : "?");
    s->name[sizeof(s->name) - 1] = 0;
    HANDLE t = CreateThread(NULL, stack_bytes, thread_entry, s, CREATE_SUSPENDED, NULL);
    if (!t) fatal("nao foi possivel criar a thread %s (pilha %u bytes)", name, stack_bytes);
#if defined(_XBOX)
    if (hw_thread >= 0 && hw_thread < 6) XSetThreadProcessor(t, (DWORD)hw_thread);
#else
    (void)hw_thread;
#endif
    if (priority) SetThreadPriority(t, priority);
    ResumeThread(t);
    CloseHandle(t);
}

void move_current_thread(int hw_thread) {
#if defined(_XBOX)
    if (hw_thread >= 0 && hw_thread < 6) XSetThreadProcessor(GetCurrentThread(), (DWORD)hw_thread);
#else
    (void)hw_thread;
#endif
}

uint64_t now_ns() {
    if (!g_qpf_ready) {
        QueryPerformanceFrequency(&g_qpf);
        g_qpf_ready = true;
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t s = uint64_t(t.QuadPart) / uint64_t(g_qpf.QuadPart);
    uint64_t r = uint64_t(t.QuadPart) % uint64_t(g_qpf.QuadPart);
    return s * 1000000000ull + r * 1000000000ull / uint64_t(g_qpf.QuadPart);
}

void sleep_ms(uint32_t ms) { Sleep(ms); }

// ---- arquivos ----

bool File::open_read(const std::string &path) {
    close();
    h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    return is_open();
}

bool File::open_rw(const std::string &path, bool create) {
    close();
    h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, create ? OPEN_ALWAYS : OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    return is_open();
}

void File::close() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
}

uint32_t File::read_at(uint64_t off, void *dst, uint32_t n) {
    if (!is_open()) return 0;
    LONG hi = LONG(off >> 32);
    SetFilePointer(h, LONG(off & 0xFFFFFFFFu), &hi, FILE_BEGIN);
    DWORD got = 0;
    if (!ReadFile(h, dst, n, &got, NULL)) return 0;
    return got;
}

uint32_t File::write_at(uint64_t off, const void *src, uint32_t n) {
    if (!is_open()) return 0;
    LONG hi = LONG(off >> 32);
    SetFilePointer(h, LONG(off & 0xFFFFFFFFu), &hi, FILE_BEGIN);
    DWORD done = 0;
    if (!WriteFile(h, src, n, &done, NULL)) return 0;
    return done;
}

uint64_t File::size() {
    if (!is_open()) return 0;
    LARGE_INTEGER s;
    s.QuadPart = 0;
    GetFileSizeEx(h, &s);
    return uint64_t(s.QuadPart);
}

bool File::set_size(uint64_t n) {
    if (!is_open()) return false;
    LONG hi = LONG(n >> 32);
    SetFilePointer(h, LONG(n & 0xFFFFFFFFu), &hi, FILE_BEGIN);
    return SetEndOfFile(h) != 0;
}

void File::flush() {
    if (is_open()) FlushFileBuffers(h);
}

bool exists(const std::string &path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool is_dir(const std::string &path) {
    DWORD a = GetFileAttributesA(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool make_dirs(const std::string &path) {
    if (path.empty() || is_dir(path)) return true;
    std::string p = parent(path);
    if (!p.empty() && p != path && !is_dir(p)) make_dirs(p);
    return CreateDirectoryA(path.c_str(), NULL) != 0 || is_dir(path);
}

bool make_dir(const std::string &path) { return CreateDirectoryA(path.c_str(), NULL) != 0 || is_dir(path); }
bool remove_dir(const std::string &path) { return RemoveDirectoryA(path.c_str()) != 0; }
bool remove_file(const std::string &path) { return DeleteFileA(path.c_str()) != 0; }

bool remove_tree(const std::string &path) {
    if (!is_dir(path)) return remove_file(path);
    std::vector<DirEntry> es = list_dir(path);
    for (size_t i = 0; i < es.size(); i++) {
        std::string p = join(path, es[i].name);
        if (es[i].dir) remove_tree(p);
        else remove_file(p);
    }
    return RemoveDirectoryA(path.c_str()) != 0;
}

bool rename_path(const std::string &from, const std::string &to) { return MoveFileA(from.c_str(), to.c_str()) != 0; }

std::vector<DirEntry> list_dir(const std::string &path) {
    std::vector<DirEntry> out;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(join(path, "*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        DirEntry e;
        e.name = fd.cFileName;
        e.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        out.push_back(e);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return out;
}

bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    File f;
    if (!f.open_read(path)) return false;
    uint64_t n = f.size();
    out.resize(size_t(n));
    return n == 0 || f.read_at(0, &out[0], uint32_t(n)) == n;
}

bool write_file(const std::string &path, const void *data, size_t n) {
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    BOOL ok = n == 0 || WriteFile(h, data, DWORD(n), &w, NULL);
    CloseHandle(h);
    return ok && w == n;
}

std::string join(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    char last = a[a.size() - 1];
    if (last == '\\' || last == '/' || last == ':') return a + b;
    return a + "\\" + b;
}

std::string parent(const std::string &path) {
    size_t k = path.find_last_of("\\/");
    if (k == std::string::npos) return std::string();
    return path.substr(0, k);
}

std::string data_dir() {
#if defined(_XBOX)
    return "game:\\";
#else
    const char *env = getenv("NSMB2_DATA_DIR");
    if (env && *env) return env;
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string p(exe, n);
    return parent(p);
#endif
}

}  // namespace os
