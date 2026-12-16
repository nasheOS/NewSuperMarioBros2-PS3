// Ponto de entrada do runtime do NSMB2 (PC para verificacao, Xbox 360 para o port).
//
// Ordem como no NSMB2 Recompiled (src/main.cpp, MIT, Okxmir): abre o jogo, confere o codigo, monta a memoria,
// carrega a imagem, inicializa o kernel e entrega o processador para a thread principal do jogo. Antes de rodar,
// dois autotestes portados de la: a rotina nativa de BSS (0x00100024) executada pelo codigo recompilado, e as cores
// RGB565 atravessando alvo de renderizacao + transferencia. Os resultados vao para o log.
#include "core/diag.h"
#include "core/base.h"
#include "core/dump.h"
#include "core/loader.h"
#include "core/log.h"
#include "core/mem.h"
#include "core/os.h"
#include "frontend/frontend.h"
#include "include/recomp.h"
#include "kernel/kernel.h"
#include "video/internal.h"
#if defined(_PS3)
#include <cell/sysmodule.h>
#endif

#define NSMB2_VERSION "nsmb2-x360 runtime 0.4.2 (2026-12-08, interrupcoes com o jogo parado, teste 19)"

namespace watchdog {
void start();
}
namespace profiler {
void start();
}

namespace {

// a rotina de BSS do jogo, executada pelo codigo recompilado, zera exatamente o .bss e preserva as bordas
bool selftest_bss(const GameImage &image) {
    const uint32_t address = 0x00100024;
    RecompFn fn = recomp_lookup(address);
    if (!fn) {
        LOG("autoteste BSS: rotina %08x ausente", address);
        return false;
    }
    uint32_t start = image.data_end, size = image.bss_size;
    uint8_t before = *mem::ptr(start - 1), after = *mem::ptr(start + size);
    memset(mem::ptr(start), 0xA5, size);
    *mem::ptr(start - 1) = 0x4B;
    *mem::ptr(start + size) = 0x37;
    Ctx state;
    memset(&state, 0, sizeof(state));
    LOG("autoteste BSS: executando rotina recompilada %08x (bss %08x+%08x)...", address, start, size);
    fn(&state);
    bool cleared = true;
    for (uint32_t i = 0; i < size && cleared; i++) cleared = mem::ptr(start)[i] == 0;
    bool ok = cleared && state.r[0] == start + size && state.r[1] == start + size && *mem::ptr(start - 1) == 0x4B &&
              *mem::ptr(start + size) == 0x37;
    *mem::ptr(start - 1) = before;
    *mem::ptr(start + size) = after;
    memset(mem::ptr(start), 0, size);
    LOG("autoteste BSS: rotina nativa em %08x %s (%u bytes, r0=%08x r1=%08x)", address, ok ? "OK" : "FALHOU", size,
        state.r[0], state.r[1]);
    return ok;
}

// cores RGB565 atravessam o alvo de renderizacao do PICA e a transferencia de tela sem mudar
bool selftest_colors() {
    uint8_t render_target[8 * 8 * 2], scanout[8 * 8 * 2];
    memset(render_target, 0, sizeof(render_target));
    memset(scanout, 0, sizeof(scanout));
    const uint32_t gx_rgb565 = 2u << 8 | 2u << 12;
    static const uint8_t colors[6][3] = {{0, 0, 0}, {132, 130, 132}, {255, 255, 255}, {255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    static const uint16_t packed[6] = {0x0000, 0x8410, 0xFFFF, 0xF800, 0x07E0, 0x001F};
    uint32_t format = pica::render_target_format(3u << 16);
    bool ok = pica::render_target_format(2u << 16) == pica::FB_RGB5A1 && format == pica::FB_RGB565;
    for (uint32_t x = 0; x < 6; x++)
        pica::fb_encode(format, pica::rgba(colors[x][0], colors[x][1], colors[x][2], 255),
                        render_target + pica::morton8(x, 0) * 2);
    pica::convert_transfer(render_target, 8, 8, scanout, 8, 8, gx_rgb565);
    for (uint32_t x = 0; x < 6; x++) ok = ok && pica::load16(scanout + x * 2) == packed[x];
    LOG("autoteste cores: RGB565 pelo alvo e pela transferencia %s", ok ? "OK" : "FALHOU");
    return ok;
}

#if !defined(_PS3)
// relatorio de excecao (PC: filtro global; Xbox: crash_filter de cada thread)
void describe_crash(EXCEPTION_POINTERS *info, const char *where) {
    (void)where;
    const EXCEPTION_RECORD &r = *info->ExceptionRecord;
#if defined(_XBOX)
    const CONTEXT &c = *info->ContextRecord;
    LOG("  iar=%08x lr=%08x r1=%08x r3=%08x r4=%08x r5=%08x", (unsigned)c.Iar, (unsigned)c.Lr, (unsigned)c.Gpr1,
        (unsigned)c.Gpr3, (unsigned)c.Gpr4, (unsigned)c.Gpr5);
    if (r.ExceptionCode == 0xE06D7363) LOG("  (excecao de C++: provavelmente falta de memoria em new/vector)");
    MEMORYSTATUS ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);
    LOG("  memoria livre %u MB de %u MB", unsigned(ms.dwAvailPhys >> 20), unsigned(ms.dwTotalPhys >> 20));
#endif
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2) {
        uint32_t guest = 0;
        if (recomp_mem && mem::guest_address((void *)r.ExceptionInformation[1], &guest))
            LOG("  acesso %s no endereco do convidado %08x", r.ExceptionInformation[0] ? "de escrita" : "de leitura",
                guest);
        else
            LOG("  acesso ao endereco do host %p", (void *)r.ExceptionInformation[1]);
    }
#if defined(RECOMP_TRACE_RING)
    {
        char line[64 * 10 + 1];
        int n = 0;
        uint32_t pos = recomp_ring_pos;
        for (uint32_t i = 0; i < 64; i++) n += _snprintf(line + n, sizeof(line) - n, " %08x", recomp_ring[(pos + i) & 63]);
        line[sizeof(line) - 1] = 0;
        LOG("  ultimas funcoes do jogo (antiga -> recente):%s", line);
    }
#endif
    kernel::dump_threads();
    log_flush();
}

#if !defined(_XBOX)
LONG WINAPI report_crash(EXCEPTION_POINTERS *info) {
    LOG("[FATAL] excecao %08x em %p", (unsigned)info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress);
    describe_crash(info, "?");
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif
#endif // !_PS3

void run();
void run_thunk(void *) {
#if defined(_PS3)
    crash_hook = nullptr;
#else
    crash_hook = describe_crash;
#endif
    diag::init();
    diag::register_thread("principal (D3D)");
    run();
}

// teste do relatorio de excecao: com o arquivo nsmb2_teste_excecao.txt na pasta do jogo, uma thread gera uma excecao
// aos 20 s ("1" = RaiseException; "2" = acesso invalido a memoria, que o Xenia nao entrega ao jogo)
#if !defined(_PS3)
void crash_test(void *arg) {
    os::sleep_ms(20000);
    if (arg) {
        LOG("teste de excecao: acesso invalido de proposito");
        *(volatile uint32_t *)(uintptr_t)0x10 = 1;
    }
    LOG("teste de excecao: RaiseException");
    RaiseException(0xE0000001u, 0, 0, NULL);
}
#endif

void run() {
    LOG("%s", NSMB2_VERSION);
    frontend::init();
    open_game_dump();
    mem::init();
    GameImage image = load_game();
#if defined(_PS3)
    watchdog::start();  // temprano: latido/dumps si el codigo recompilado se cuelga en los autotests
#endif
    bool bss = selftest_bss(image);
    bool colors = selftest_colors();
    if (!bss) fatal("o codigo recompilado nao passou no autoteste da rotina de BSS");
    (void)colors;
    LOG("inicio: kernel");
#if !defined(_PS3)
    watchdog::start();
#endif
    profiler::start();
#if !defined(_PS3)
    {
        std::vector<uint8_t> flag;
        if (os::read_file(os::join(os::data_dir(), "nsmb2_teste_excecao.txt"), flag))
            os::start_thread(crash_test, (!flag.empty() && flag[0] == '2') ? (void *)1 : nullptr, 64 * 1024, -1, 0,
                             "teste de excecao");
    }
#endif
    kernel::init(image);
    kernel::selftest_lock_spin();
    kernel::selftest_snd_queue_guard();
    kernel::start(image);
    frontend::run_loop();
}

}  // namespace

#if defined(_PS3)
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    // LV2: cargar modulos del sistema antes de usar cellFs (mismo patron que los samples 475).
    cellSysmoduleLoadModule(CELL_SYSMODULE_FS);
    cellSysmoduleLoadModule(CELL_SYSMODULE_IO);
    os::make_dirs(os::data_dir());
    std::string log_path = os::join(os::data_dir(), "nsmb2.log");
    log_init(log_path.c_str());
    mem::init();  // PS3: reservar la VA mmapper antes de que GCM/audio/malloc fragmenten el pool
    run_thunk(nullptr);
    return 0;
}
#elif defined(_XBOX)
void __cdecl main() {
    log_init("game:\\nsmb2.log");
    {
        std::vector<uint8_t> trace;
        if (os::read_file("game:\\nsmb2_trace.txt", trace) && !trace.empty()) {
            std::string list(trace.begin(), trace.end());
            log_trace_config(list.c_str());
        }
    }
    os::run_guarded(run_thunk, nullptr, "principal");
}
#else
int main(int argc, char **argv) {
    (void)argc, (void)argv;
    SetUnhandledExceptionFilter(report_crash);
    std::string log_path = os::join(os::data_dir(), "nsmb2.log");
    log_init(log_path.c_str());
    const char *trace = getenv("NSMB2_TRACE");
    if (trace) log_trace_config(trace);
    run_thunk(nullptr);
    return 0;
}
#endif
