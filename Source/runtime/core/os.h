#pragma once
// Camada de sistema comum ao PC e ao Xbox 360, so com a API Win32 que o XDK tambem tem (sem <thread>/<mutex>,
// que o VS2010 nao traz). Caminhos sempre com barra invertida (licao SOR-4 da base).
#include "base.h"
#if defined(_PS3)
#include <sys/synchronization.h>
#include <sys/ppu_thread.h>
#endif

namespace os {

struct Mutex {
#if defined(_PS3)
    sys_mutex_t handle;
    Mutex();
    ~Mutex();
    void lock();
    void unlock();
    bool try_lock();
#else
    CRITICAL_SECTION cs;
    Mutex() { InitializeCriticalSection(&cs); }
    ~Mutex() { DeleteCriticalSection(&cs); }
    void lock() { EnterCriticalSection(&cs); }
    void unlock() { LeaveCriticalSection(&cs); }
    bool try_lock() { return TryEnterCriticalSection(&cs) != 0; }
#endif

private:
    Mutex(const Mutex &);
    Mutex &operator=(const Mutex &);
};

// equivalente ao std::unique_lock
struct Lock {
    Mutex *m;
    bool held;
    explicit Lock(Mutex &mu) : m(&mu), held(true) { m->lock(); }
    ~Lock() {
        if (held) m->unlock();
    }
    void lock() {
        m->lock();
        held = true;
    }
    void unlock() {
        held = false;
        m->unlock();
    }

private:
    Lock(const Lock &);
    Lock &operator=(const Lock &);
};

struct Event {
#if defined(_PS3)
    sys_semaphore_t handle;
    explicit Event(bool manual_reset = false);
    ~Event();
    void set();
    void reset();
    bool wait(uint32_t ms);
#else
    HANDLE h;
    explicit Event(bool manual_reset = false) : h(CreateEventA(NULL, manual_reset, FALSE, NULL)) {}
    ~Event() { CloseHandle(h); }
    void set() { SetEvent(h); }
    void reset() { ResetEvent(h); }
    // true = sinalizado; false = tempo esgotado
    bool wait(uint32_t ms) { return WaitForSingleObject(h, ms == 0xFFFFFFFFu ? INFINITE : ms) == WAIT_OBJECT_0; }
#endif

private:
    Event(const Event &);
    Event &operator=(const Event &);
};

// thread do host; hw_thread < 0 = qualquer (no Xbox, 0-5 fixa o hardware thread)
void start_thread(void (*fn)(void *), void *arg, uint32_t stack_bytes, int hw_thread, int priority, const char *name);
// Xbox: muda a thread atual para outra hardware thread (0-5); no PC nao faz nada
void move_current_thread(int hw_thread);

// roda fn(arg); no Xbox, com excecao: relatorio no log (crash_filter) e a thread fica parada
void run_guarded(void (*fn)(void *), void *arg, const char *name);

uint64_t now_ns();
void sleep_ms(uint32_t ms);

// ---- arquivos ----
struct File {
#if defined(_PS3)
    int fd;
    File() : fd(-1) {}
    bool is_open() const { return fd >= 0; }
#else
    HANDLE h;
    File() : h(INVALID_HANDLE_VALUE) {}
    bool is_open() const { return h != INVALID_HANDLE_VALUE; }
#endif
    ~File() { close(); }
    bool open_read(const std::string &path);
    bool open_rw(const std::string &path, bool create);
    void close();
    uint32_t read_at(uint64_t off, void *dst, uint32_t n);
    uint32_t write_at(uint64_t off, const void *src, uint32_t n);
    uint64_t size();
    bool set_size(uint64_t n);
    void flush();

private:
    File(const File &);
    File &operator=(const File &);
};

struct DirEntry {
    std::string name;
    bool dir;
    uint64_t size;
};

bool exists(const std::string &path);
bool is_dir(const std::string &path);
bool make_dirs(const std::string &path);
bool make_dir(const std::string &path);    // un solo nivel (CreateDirectory)
bool remove_dir(const std::string &path);  // directorio vacio (RemoveDirectory)
bool remove_file(const std::string &path);
bool remove_tree(const std::string &path);
bool rename_path(const std::string &from, const std::string &to);
std::vector<DirEntry> list_dir(const std::string &path);
bool read_file(const std::string &path, std::vector<uint8_t> &out);
bool write_file(const std::string &path, const void *data, size_t n);
std::string join(const std::string &a, const std::string &b);
std::string parent(const std::string &path);
// pasta dos dados do port: Xbox "game:\", PC a pasta do executavel (ou NSMB2_DATA_DIR)
std::string data_dir();
#if defined(_PS3)
struct CalendarTime { int year, month, day, hour, minute, second; };
void local_time(CalendarTime *out);
uint64_t time_1900_ms();
void yield();
#endif

}  // namespace os
