#pragma once
#if defined(_PS3) && !defined(__STDC_LIMIT_MACROS)
#define __STDC_LIMIT_MACROS 1  // SNC <stdint.h> solo expone INT32_MAX en C++ con esto
#endif
// NSMB2-X360 runtime: definicoes comuns. O mesmo codigo compila no PC x64 (verificacao, MSVC moderno) e no
// Xbox 360 (cl 16 do XDK). Dialeto: C++ do VS2010, conferido no cl 16 (aceita auto, lambdas, nullptr,
// shared_ptr, std::function, override; recusa enum class, for por intervalo, inicializador dentro da classe,
// templates variadicos, constexpr e lambda generica).
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include <float.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#if defined(_XBOX)
#ifndef NOMINMAX
#define NOMINMAX  // o xtl.h define min/max como macros, que quebram std::min e membros chamados max
#endif
#include <xtl.h>
#ifndef INVALID_FILE_ATTRIBUTES
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)  // ausente no XDK
#endif
#elif defined(_PS3)
// PS3 PPU is big-endian and does not provide Win32 types/APIs.
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(_PS3)
#define NORETURN __attribute__((noreturn))
typedef int32_t LONG;
struct EXCEPTION_POINTERS;
#ifndef WINAPI
#define WINAPI
#endif
// Minimal atomic helpers used by the shared runtime on PPU.
inline LONG InterlockedIncrement(volatile LONG *p) { return __sync_add_and_fetch(p, 1); }
inline LONG InterlockedDecrement(volatile LONG *p) { return __sync_sub_and_fetch(p, 1); }
inline LONG InterlockedExchange(volatile LONG *p, LONG v) { return __sync_lock_test_and_set(p, v); }
inline void MemoryBarrier() { __sync_synchronize(); }
#ifndef _snprintf
#define _snprintf snprintf
#endif
#ifndef _vsnprintf
#define _vsnprintf vsnprintf
#endif
// SNC 4.75 (frontend EDG, configuracion C++03 cerrada): no acepta el keyword nullptr ni
// override por linea de comandos. Son identificadores para el parser, asi que el macro
// vacio/de NULL es seguro en este dialecto (verificado compilando con ps3ppusnc).
#ifndef nullptr
#define nullptr NULL
#endif
#define override
inline size_t strnlen(const char *s, size_t maxn) {
    size_t n = 0;
    while (n < maxn && s[n]) n++;
    return n;
}
// LV2 no tiene entorno de proceso: getenv() no existe en la libc de SNC.
inline char *getenv(const char *) { return 0; }
#else
#define NORETURN __declspec(noreturn)
#endif

#if defined(_PS3)
// ---- Shim C++03 minimo para SNC 4.75 ------------------------------------------------------------
// La STL de SNC (Dinkumware pre-C++11) no trae shared_ptr/weak_ptr/std::function. El runtime los usa
// en kernel/servicios. Implementacion intrusiva de conteo atomico (__sync_* del PPU), solo _PS3:
// no cambia el codigo compartido de PC/Xbox. Soporta lo que usa el runtime: copias, conversiones
// derivado->base, static/dynamic_pointer_cast, make_shared de 0..3 args, weak_ptr::lock() y
// enable_shared_from_this<Object/Service> (bind por deduccion contra la base enable_*).
namespace std {
struct _SpCtrlBase {
    volatile long strong;
    volatile long weak;  // incluye 1 referencia implicita mientras strong > 0
    explicit _SpCtrlBase(long s) : strong(s), weak(1) {}
    virtual ~_SpCtrlBase() {}
    virtual void dispose() = 0;
};
template <class T> struct _SpCtrl : _SpCtrlBase {
    T *ptr;
    explicit _SpCtrl(T *p) : _SpCtrlBase(1), ptr(p) {}
    void dispose() { delete ptr; ptr = 0; }
};
struct _SpAdoptTag {};
template <class T> class shared_ptr;
template <class T> class weak_ptr;
template <class T> class enable_shared_from_this {
public:
    _SpCtrlBase *_sp_ctrl;
    void *_sp_ptr;
    enable_shared_from_this() : _sp_ctrl(0), _sp_ptr(0) {}
    enable_shared_from_this(const enable_shared_from_this &) : _sp_ctrl(0), _sp_ptr(0) {}
    enable_shared_from_this &operator=(const enable_shared_from_this &) { return *this; }
    ~enable_shared_from_this() {}
    shared_ptr<T> shared_from_this();
    shared_ptr<const T> shared_from_this() const;
};
template <class T> class shared_ptr {
    template <class> friend class shared_ptr;
    template <class> friend class weak_ptr;
    T *_ptr;
    _SpCtrlBase *_ctrl;
    template <class B> void _bind_esft(T *p, enable_shared_from_this<B> *e) { e->_sp_ctrl = _ctrl; e->_sp_ptr = (void *)p; }
    void _bind_esft(T *, ...) {}
    void _release_strong() {
        if (_ctrl && __sync_sub_and_fetch(&_ctrl->strong, 1) == 0) {
            _ctrl->dispose();
            if (__sync_sub_and_fetch(&_ctrl->weak, 1) == 0) delete _ctrl;
        }
        _ctrl = 0; _ptr = 0;
    }
    void _release_weak() {
        if (_ctrl && __sync_sub_and_fetch(&_ctrl->weak, 1) == 0) delete _ctrl;
        _ctrl = 0; _ptr = 0;
    }
    friend class enable_shared_from_this<T>;
public:
    typedef T element_type;
    shared_ptr() : _ptr(0), _ctrl(0) {}
    shared_ptr(T *p) : _ptr(p), _ctrl(0) {
        if (p) { _ctrl = new _SpCtrl<T>(p); _bind_esft(p, p); }
    }
    shared_ptr(T *p, _SpCtrlBase *c, _SpAdoptTag) : _ptr(p), _ctrl(c) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->strong, 1);
    }
    template <class U> shared_ptr(const shared_ptr<U> &o, T *p) : _ptr(p), _ctrl(o._ctrl) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->strong, 1);
    }
    template <class U> shared_ptr(const shared_ptr<U> &o) : _ptr(o._ptr), _ctrl(o._ctrl) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->strong, 1);
    }
    shared_ptr(const shared_ptr &o) : _ptr(o._ptr), _ctrl(o._ctrl) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->strong, 1);
    }
    ~shared_ptr() { _release_strong(); }
    shared_ptr &operator=(const shared_ptr &o) {
        if (this != &o) { shared_ptr tmp(o); _release_strong(); _ptr = tmp._ptr; _ctrl = tmp._ctrl; tmp._ctrl = 0; tmp._ptr = 0; }
        return *this;
    }
    template <class U> shared_ptr &operator=(const shared_ptr<U> &o) {
        shared_ptr tmp(o); _release_strong(); _ptr = tmp._ptr; _ctrl = tmp._ctrl; tmp._ctrl = 0; tmp._ptr = 0;
        return *this;
    }
    void reset(T *p = 0) { _release_strong(); _ptr = p; if (p) { _ctrl = new _SpCtrl<T>(p); _bind_esft(p, p); } }
    void swap(shared_ptr &o) { T *tp = _ptr; _ptr = o._ptr; o._ptr = tp; _SpCtrlBase *tc = _ctrl; _ctrl = o._ctrl; o._ctrl = tc; }
    T *get() const { return _ptr; }
    T &operator*() const { return *_ptr; }
    T *operator->() const { return _ptr; }
    operator bool() const { return _ptr != 0; }
    bool operator==(T *p) const { return _ptr == p; }
    bool operator!=(T *p) const { return _ptr != p; }
    template <class U> bool operator==(const shared_ptr<U> &o) const { return _ptr == (void *)o._ptr; }
    template <class U> bool operator!=(const shared_ptr<U> &o) const { return _ptr != (void *)o._ptr; }
    long use_count() const { return _ctrl ? _ctrl->strong : 0; }
    bool unique() const { return use_count() == 1; }
};
template <class T> class weak_ptr {
    template <class> friend class shared_ptr;
    template <class> friend class weak_ptr;
    T *_ptr;
    _SpCtrlBase *_ctrl;
    void _release() {
        if (_ctrl && __sync_sub_and_fetch(&_ctrl->weak, 1) == 0) delete _ctrl;
        _ctrl = 0; _ptr = 0;
    }
public:
    weak_ptr() : _ptr(0), _ctrl(0) {}
    template <class U> weak_ptr(const shared_ptr<U> &o) : _ptr(o._ptr), _ctrl(o._ctrl) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->weak, 1);
    }
    weak_ptr(const weak_ptr &o) : _ptr(o._ptr), _ctrl(o._ctrl) {
        if (_ctrl) __sync_add_and_fetch(&_ctrl->weak, 1);
    }
    ~weak_ptr() { _release(); }
    template <class U> weak_ptr &operator=(const shared_ptr<U> &o) {
        weak_ptr tmp(o); _release(); _ptr = tmp._ptr; _ctrl = tmp._ctrl; tmp._ctrl = 0; tmp._ptr = 0;
        return *this;
    }
    weak_ptr &operator=(const weak_ptr &o) {
        if (this != &o) { weak_ptr tmp(o); _release(); _ptr = tmp._ptr; _ctrl = tmp._ctrl; tmp._ctrl = 0; tmp._ptr = 0; }
        return *this;
    }
    void reset() { _release(); }
    long use_count() const { return _ctrl ? _ctrl->strong : 0; }
    bool expired() const { return use_count() == 0; }
    shared_ptr<T> lock() const {
        if (!_ctrl) return shared_ptr<T>();
        // incrementar solo si strong > 0, sin resucitar un objeto ya destruido
        for (;;) {
            long s = _ctrl->strong;
            if (s <= 0) return shared_ptr<T>();
            if (__sync_bool_compare_and_swap(&_ctrl->strong, s, s + 1)) break;
        }
        shared_ptr<T> r; r._ptr = _ptr; r._ctrl = _ctrl;  // el CAS ya tomo la referencia de r
        return r;
    }
};
template <class T> shared_ptr<T> enable_shared_from_this<T>::shared_from_this() {
    if (!_sp_ctrl) return shared_ptr<T>();
    shared_ptr<T> r((T *)_sp_ptr, _sp_ctrl, _SpAdoptTag());
    return r;
}
template <class T> shared_ptr<const T> enable_shared_from_this<T>::shared_from_this() const {
    if (!_sp_ctrl) return shared_ptr<const T>();
    shared_ptr<const T> r((const T *)_sp_ptr, _sp_ctrl, _SpAdoptTag());
    return r;
}
template <class T, class U> shared_ptr<T> static_pointer_cast(const shared_ptr<U> &o) {
    return shared_ptr<T>(o, static_cast<T *>(o.get()));
}
template <class T, class U> shared_ptr<T> dynamic_pointer_cast(const shared_ptr<U> &o) {
    T *p = dynamic_cast<T *>(o.get());
    if (!p) return shared_ptr<T>();
    return shared_ptr<T>(o, p);
}
template <class T, class U> shared_ptr<T> const_pointer_cast(const shared_ptr<U> &o) {
    return shared_ptr<T>(o, const_cast<T *>(o.get()));
}
template <class T> shared_ptr<T> make_shared() { return shared_ptr<T>(new T); }
template <class T, class A1> shared_ptr<T> make_shared(A1 a1) { return shared_ptr<T>(new T(a1)); }
template <class T, class A1, class A2> shared_ptr<T> make_shared(A1 a1, A2 a2) { return shared_ptr<T>(new T(a1, a2)); }
template <class T, class A1, class A2, class A3> shared_ptr<T> make_shared(A1 a1, A2 a2, A3 a3) {
    return shared_ptr<T>(new T(a1, a2, a3));
}
// std::function<void()> minimo (los timers del kernel). Solo especializacion void().
template <typename S> class function;
template <> class function<void()> {
    struct HolderBase {
        virtual ~HolderBase() {}
        virtual HolderBase *clone() const = 0;
        virtual void call() = 0;
    };
    template <class F> struct Holder : HolderBase {
        F f;
        explicit Holder(const F &fn) : f(fn) {}
        HolderBase *clone() const { return new Holder<F>(f); }
        void call() { f(); }
    };
    HolderBase *_h;
public:
    function() : _h(0) {}
    template <class F> function(F fn) : _h(new Holder<F>(fn)) {}
    function(const function &o) : _h(o._h ? o._h->clone() : 0) {}
    ~function() { delete _h; }
    function &operator=(const function &o) {
        if (this != &o) { delete _h; _h = o._h ? o._h->clone() : 0; }
        return *this;
    }
    template <class F> function &operator=(F fn) { delete _h; _h = new Holder<F>(fn); return *this; }
    void operator()() const { if (_h) _h->call(); }
    operator bool() const { return _h != 0; }
    void swap(function &o) { HolderBase *t = _h; _h = o._h; o._h = t; }
};
}  // namespace std
#endif  // _PS3 shim std

template <class T> inline T clampv(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }
template <class T> inline T min3(T a, T b, T c) { return std::min(a, std::min(b, c)); }
template <class T> inline T max3(T a, T b, T c) { return std::max(a, std::max(b, c)); }

// ---- little-endian em ponteiros do host (memoria do convidado, arquivos do jogo) ----
// No Xbox: load volatile + inversao (o cl 16 dobra lwbrx depois de stwbrx sem inverter: NSMB2-02).
#if defined(_XBOX)
inline uint16_t le16(const uint8_t *p) { return _byteswap_ushort(*(const volatile uint16_t *)p); }
inline uint32_t le32(const uint8_t *p) { return _byteswap_ulong(*(const volatile uint32_t *)p); }
inline void put16(uint8_t *p, uint32_t v) { __storeshortbytereverse((unsigned short)v, 0, p); }
inline void put32(uint8_t *p, uint32_t v) { __storewordbytereverse(v, 0, p); }
#elif defined(_PS3)
inline uint16_t le16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return (uint16_t)((v >> 8) | (v << 8)); }
inline uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24); }
inline void put16(uint8_t *p, uint32_t v) { uint16_t h = (uint16_t)((v >> 8) | (v << 8)); memcpy(p, &h, 2); }
inline void put32(uint8_t *p, uint32_t v) { uint32_t h = ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24); memcpy(p, &h, 4); }
#else
inline uint16_t le16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
inline uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline void put16(uint8_t *p, uint32_t v) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
inline void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
#endif
inline uint64_t le64(const uint8_t *p) { return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32); }
inline void put64(uint8_t *p, uint64_t v) {
    put32(p, uint32_t(v));
    put32(p + 4, uint32_t(v >> 32));
}
inline float bits_float(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}
inline uint32_t float_bits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

// funcoes do C99 que o math.h do VS2010 nao tem
inline double c99_trunc(double x) { return x < 0 ? ceil(x) : floor(x); }
inline float fminf_(float a, float b) { return a < b ? a : b; }
inline float fmaxf_(float a, float b) { return a > b ? a : b; }
inline bool is_nan(float f) { return f != f; }
inline bool is_finite(float f) {
#if defined(_PS3)
    return isfinite(f) != 0;
#else
    return _finite(f) != 0;
#endif
}
inline long round_half_away(float v) { return v >= 0 ? long(v + 0.5f) : long(v - 0.5f); }
inline float exp2_(float x) { return (float)pow(2.0, (double)x); }
inline float log2_(float x) { return (float)(log((double)x) / 0.69314718055994530942); }

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))
