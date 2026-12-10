// Native PS3 PPU implementation of the shared os:: API (SN Systems / SDK 4.75).
// Compile this instead of core/os.cpp on PS3.
#include "diag.h"
#include "os.h"
#include "log.h"
#if defined(_PS3)
#include <cell/fs/cell_fs_file_api.h>  // SDK 475: la API de directorios (Opendir/Readdir/Dirent) vive aqui
#include <sys/sys_time.h>  // SDK 475: sys_time_get_system_time() vive aqui
#include <sys/timer.h>
#include <sys/ppu_thread.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>

namespace os {
namespace {
struct ThreadStart { void (*fn)(void *); void *arg; char name[32]; };
void thread_entry(uint64_t raw) {
    ThreadStart *s = (ThreadStart *)(uintptr_t)raw;
    ThreadStart local = *s;
    delete s;
    diag::register_thread(local.name);
    run_guarded(local.fn, local.arg, local.name);
    sys_ppu_thread_exit(0);
}
std::string native_path(const std::string &in) {
    std::string p = in;
    for (size_t i = 0; i < p.size(); ++i) if (p[i] == '\\') p[i] = '/';
    return p;
}
}

Mutex::Mutex() {
    sys_mutex_attribute_t attr;
    sys_mutex_attribute_initialize(attr);
    attr.attr_protocol = SYS_SYNC_PRIORITY;
    attr.attr_recursive = SYS_SYNC_RECURSIVE; // Windows CRITICAL_SECTION semantics
    if (sys_mutex_create(&handle, &attr) != CELL_OK) fatal("os: sys_mutex_create falhou");
}
Mutex::~Mutex() { sys_mutex_destroy(handle); }
void Mutex::lock() { sys_mutex_lock(handle, 0); }
void Mutex::unlock() { sys_mutex_unlock(handle); }
bool Mutex::try_lock() { return sys_mutex_trylock(handle) == CELL_OK; }

Event::Event(bool manual_reset) {
    (void)manual_reset; // Current runtime uses auto-reset events; reset() explicitly drains the semaphore.
    sys_semaphore_attribute_t attr;
    sys_semaphore_attribute_initialize(attr);
    if (sys_semaphore_create(&handle, &attr, 0, 1) != CELL_OK) fatal("os: sys_semaphore_create falhou");
}
Event::~Event() { sys_semaphore_destroy(handle); }
void Event::set() { sys_semaphore_post(handle, 1); }
void Event::reset() { while (sys_semaphore_trywait(handle) == CELL_OK) {} }
bool Event::wait(uint32_t ms) {
    usecond_t timeout = ms == 0xFFFFFFFFu ? 0 : (usecond_t)ms * 1000u;
    return sys_semaphore_wait(handle, timeout) == CELL_OK;
}

void run_guarded(void (*fn)(void *), void *arg, const char *name) {
    (void)name;
    // LV2 no expone SEH de Win32 y SNC se compila sin excepciones (-fno-exceptions):
    // la guardia queda en registrar la thread; un fallo duro lo reporta el watchdog.
    diag::register_thread(name ? name : "?");
    fn(arg);
}
void start_thread(void (*fn)(void *), void *arg, uint32_t stack_bytes, int hw_thread, int priority, const char *name) {
    (void)hw_thread; // PPU thread affinity is not exposed by the portable runtime interface.
    ThreadStart *s = new ThreadStart;
    s->fn = fn; s->arg = arg;
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "?");
    s->name[sizeof(s->name) - 1] = 0;
    sys_ppu_thread_t tid = 0;
    int p = priority == 0 ? 1000 : clampv(1000 - priority * 50, 100, 3000);
    int rc = sys_ppu_thread_create(&tid, thread_entry, (uint64_t)(uintptr_t)s, p,
                                   (size_t)std::max<uint32_t>(stack_bytes, 64 * 1024),
                                   SYS_PPU_THREAD_CREATE_JOINABLE, s->name);
    if (rc != CELL_OK) { delete s; fatal("os: nao foi possivel criar thread %s (%08x)", name ? name : "?", (unsigned)rc); }
    sys_ppu_thread_detach(tid);
}
void move_current_thread(int hw_thread) { (void)hw_thread; }
uint64_t now_ns() { return sys_time_get_system_time() * 1000ull; }
void sleep_ms(uint32_t ms) { sys_timer_usleep((usecond_t)ms * 1000u); }
void yield() { sys_ppu_thread_yield(); }

bool File::open_read(const std::string &path) {
    close();
    return cellFsOpen(native_path(path).c_str(), CELL_FS_O_RDONLY, &fd, 0, 0) == CELL_FS_SUCCEEDED;
}
bool File::open_rw(const std::string &path, bool create) {
    close();
    int flags = CELL_FS_O_RDWR | (create ? CELL_FS_O_CREAT : 0);
    // SDK 475: cellFsOpen(path, flags, fd, const void* arg, uint64_t size); arg=0.
    return cellFsOpen(native_path(path).c_str(), flags, &fd, 0, 0) == CELL_FS_SUCCEEDED;
}
void File::close() { if (fd >= 0) cellFsClose(fd); fd = -1; }
uint32_t File::read_at(uint64_t off, void *dst, uint32_t n) {
    if (fd < 0) return 0;
    uint64_t pos = 0, got = 0;
    if (cellFsLseek(fd, (int64_t)off, CELL_FS_SEEK_SET, &pos) != CELL_FS_SUCCEEDED) return 0;
    if (cellFsRead(fd, dst, n, &got) != CELL_FS_SUCCEEDED) return 0;
    return (uint32_t)got;
}
uint32_t File::write_at(uint64_t off, const void *src, uint32_t n) {
    if (fd < 0) return 0;
    uint64_t pos = 0, wrote = 0;
    if (cellFsLseek(fd, (int64_t)off, CELL_FS_SEEK_SET, &pos) != CELL_FS_SUCCEEDED) return 0;
    if (cellFsWrite(fd, src, n, &wrote) != CELL_FS_SUCCEEDED) return 0;
    return (uint32_t)wrote;
}
uint64_t File::size() {
    if (fd < 0) return 0;
    CellFsStat st; memset(&st, 0, sizeof(st));
    return cellFsFstat(fd, &st) == CELL_FS_SUCCEEDED ? (uint64_t)st.st_size : 0;
}
bool File::set_size(uint64_t n) { return fd >= 0 && cellFsFtruncate(fd, n) == CELL_FS_SUCCEEDED; }
void File::flush() { if (fd >= 0) cellFsFsync(fd); }

bool exists(const std::string &path) { CellFsStat st; return cellFsStat(native_path(path).c_str(), &st) == CELL_FS_SUCCEEDED; }
bool is_dir(const std::string &path) {
    CellFsStat st; if (cellFsStat(native_path(path).c_str(), &st) != CELL_FS_SUCCEEDED) return false;
    return (st.st_mode & CELL_FS_S_IFMT) == CELL_FS_S_IFDIR;
}
bool make_dirs(const std::string &path) {
    if (path.empty() || is_dir(path)) return true;
    std::string p = parent(path); if (!p.empty() && p != path && !is_dir(p)) make_dirs(p);
    std::string n = native_path(path);
    return cellFsMkdir(n.c_str(), 0777) == CELL_FS_SUCCEEDED || is_dir(path);
}
bool make_dir(const std::string &path) {
    return cellFsMkdir(native_path(path).c_str(), 0777) == CELL_FS_SUCCEEDED || is_dir(path);
}
bool remove_dir(const std::string &path) { return cellFsRmdir(native_path(path).c_str()) == CELL_FS_SUCCEEDED; }
bool remove_file(const std::string &path) { return cellFsUnlink(native_path(path).c_str()) == CELL_FS_SUCCEEDED; }
bool remove_tree(const std::string &path) {
    if (!is_dir(path)) return remove_file(path);
    std::vector<DirEntry> entries = list_dir(path);
    for (size_t i = 0; i < entries.size(); ++i) {
        std::string child = join(path, entries[i].name);
        if (entries[i].dir) remove_tree(child); else remove_file(child);
    }
    return cellFsRmdir(native_path(path).c_str()) == CELL_FS_SUCCEEDED;
}
bool rename_path(const std::string &from, const std::string &to) {
    return cellFsRename(native_path(from).c_str(), native_path(to).c_str()) == CELL_FS_SUCCEEDED;
}
std::vector<DirEntry> list_dir(const std::string &path) {
    std::vector<DirEntry> out; int d = 0;
    if (cellFsOpendir(native_path(path).c_str(), &d) != CELL_FS_SUCCEEDED) return out;
    CellFsDirent ent; uint64_t count = 0;
    while (cellFsReaddir(d, &ent, &count) == CELL_FS_SUCCEEDED && count) {
        if (!strcmp(ent.d_name, ".") || !strcmp(ent.d_name, "..")) continue;
        DirEntry e; e.name = ent.d_name; e.dir = ent.d_type == CELL_FS_TYPE_DIRECTORY; e.size = 0;
        CellFsStat st; std::string full = join(path, e.name);
        if (cellFsStat(native_path(full).c_str(), &st) == CELL_FS_SUCCEEDED) e.size = (uint64_t)st.st_size;
        out.push_back(e);
    }
    cellFsClosedir(d); return out;
}
bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    File f; if (!f.open_read(path)) return false;
    uint64_t n = f.size(); if (n > 0xFFFFFFFFull) return false;
    out.resize((size_t)n); return n == 0 || f.read_at(0, &out[0], (uint32_t)n) == n;
}
bool write_file(const std::string &path, const void *data, size_t n) {
    if (n > 0xFFFFFFFFu) return false;
    File f; if (!f.open_rw(path, true) || !f.set_size(0)) return false;
    bool ok = n == 0 || f.write_at(0, data, (uint32_t)n) == n; f.flush(); return ok;
}
std::string join(const std::string &a, const std::string &b) {
    if (a.empty()) return b; char c = a[a.size() - 1]; return (c == '/' || c == '\\' || c == ':') ? a + b : a + "/" + b;
}
std::string parent(const std::string &p) { size_t n = p.find_last_of("/\\"); return n == std::string::npos ? std::string() : p.substr(0, n); }
std::string data_dir() {
#ifdef NSMB2_PS3_DATA_DIR
    return NSMB2_PS3_DATA_DIR;
#else
    // Paquete PS3: el juego (.cxi) va en USRDIR (/app_home). Si no esta, usar el
    // directorio temporal escribible (desarrollo por USB/HDD).
    if (exists("/app_home/NSMB2-EUR.cxi") || exists("/app_home/data/NSMB2-EUR.cxi")) return "/app_home";
    return "/dev_hdd0/tmp/nsmb2";
#endif
}
void local_time(CalendarTime *out) {
    if (!out) return;
    time_t now = time(NULL); struct tm t; memset(&t, 0, sizeof(t));
    { struct tm *lt = localtime(&now); if (lt) t = *lt; }  // SNC libc: sin localtime_r
    out->year = t.tm_year + 1900; out->month = t.tm_mon + 1; out->day = t.tm_mday;
    out->hour = t.tm_hour; out->minute = t.tm_min; out->second = t.tm_sec;
}
uint64_t time_1900_ms() { return ((uint64_t)time(NULL) + 2208988800ull) * 1000ull; }
} // namespace os
#endif // _PS3
