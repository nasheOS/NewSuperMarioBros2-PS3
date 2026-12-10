// gsp::Gpu: o servico da GPU. O jogo conversa com ele pela memoria compartilhada (filas de interrupcao, informacao
// dos framebuffers, fila de comandos GX) e alguns comandos IPC. Aqui fica o encanamento: escritas de registradores,
// interrupcoes, o ritmo do VBlank, as trocas de framebuffer e o despacho dos comandos GX para o PICA200 (video/).
// A cada VBlank os framebuffers que as telas mostrariam vao para o frontend.
//
// Portado de runtime/src/hle/gsp.cpp do Clockwork (MIT, (c) 2026 watchmakerers), com a contagem de quadros do NSMB2
// Recompiled (MIT, Okxmir: um quadro novo = um framebuffer novo na tela de cima). Big-endian: as palavras dos
// comandos GX e das trocas de buffer na memoria compartilhada sao little-endian (le32/put32).
#include "../core/diag.h"
#include "service.h"
#include "../core/log.h"
#include "../core/os.h"
#include "../frontend/frontend.h"
#include "../video/gpu.h"
#include "../video/pica.h"
#include "../audio/dsp_hle.h"

#include <deque>

namespace hle {
namespace {

const uint32_t SHARED_SIZE = 0x1000;
const uint32_t RESULT_FIRST_INIT = 0x2A07;  // RegisterInterruptRelayQueue: primeiro registro
const uint64_t VBLANK_NS = 16715000;        // ~59,83 Hz

enum Interrupt { PSC0 = 0, PSC1 = 1, PDC0 = 2, PDC1 = 3, PPF = 4, P3D = 5, DMA = 6 };

// registradores de E/S da GPU ficam no fisico 0x10400000; WriteHWRegs usa deslocamentos a partir de 0x1EB00000
const uint32_t REG_BASE = 0x1EB00000;

// enderecos do GX sao fisicos; os que os jogos usam (VRAM, FCRAM linear) voltam para o virtual
uint32_t vaddr(uint32_t paddr) {
    if (paddr >= 0x18000000 && paddr < 0x18600000) return paddr - 0x18000000 + mem::VRAM_BASE;
    if (paddr >= 0x20000000 && paddr < 0x28000000) return paddr - 0x20000000 + mem::LINEAR_BASE;
    return paddr;  // ja virtual
}

struct Lcd {
    uint32_t addr, stride, format;
};

struct Gsp;
Gsp *g_gsp = nullptr;  // o servico e unico
// Functor del VBlank (antes lambda; SNC/C++03 no tiene lambdas). Definido tras Gsp.
struct VblankTick {
    Gsp *self;
    VblankTick() : self(0) {}
    explicit VblankTick(Gsp *s) : self(s) {}
    void operator()() const;
};

struct Gsp : Service {
    std::shared_ptr<kernel::SharedMemory> shared;
    std::shared_ptr<kernel::Event> events[4];
    uint32_t threads;
    std::map<uint32_t, uint32_t> regs;  // registradores escritos
    bool vblank_started;
    uint32_t command_lists;
    Lcd lcd[2];  // o que cada tela mostra (cima, baixo)
    std::vector<uint32_t> pixels;
    os::Mutex gx_lock;
    // desempenho: quadros novos na tela de cima (NSMB2 Recompiled), VBlanks e o tempo desde o ultimo relatorio
    uint32_t frames_rendered, vblanks;
    uint32_t vblanks_merged;  // VBlanks juntados a um ainda pendente na fila
    uint64_t fps_since;
    // Teste 18: fila GX paralela. Os comandos vao para uma thread do host propria, na ordem, e a SVC volta na hora,
    // como a GPU real (o jogo segue montando o quadro seguinte e espera a interrupcao). Antes a lista rodava dentro
    // da chamada: no mapa o jogo ficava ~70% do tempo parado nela, e o codigo do jogo (~24%) somava em serie
    struct GxItem {
        uint32_t c[8];
        std::vector<uint8_t> list;  // copia do primeiro trecho da lista (STR-22: lista lida depois do jogo seguir)
    };
    bool parallel;
    os::Mutex q_lock;
    std::deque<GxItem> q;
    bool q_busy;                 // a thread GX esta com um comando (com q_lock)
    os::Event q_wake, q_done;    // tem trabalho / terminou um comando
    std::vector<std::vector<uint8_t> > spare_lists;  // buffers reaproveitados (com q_lock)
    uint32_t gx_queued, gx_inline, gx_waits;           // relatorio: na fila, na hora, envios que esperaram a fila
    uint64_t gx_wait_ns;

    Gsp() : Service("gsp::Gpu"), threads(0), vblank_started(false), command_lists(0), frames_rendered(0), vblanks(0),
            vblanks_merged(0), fps_since(0), parallel(false), q_busy(false), gx_queued(0), gx_inline(0), gx_waits(0),
            gx_wait_ns(0) {
        g_gsp = this;
        shared = std::make_shared<kernel::SharedMemory>();
        shared->size = SHARED_SIZE;
        shared->name = "GSP";
        memset(lcd, 0, sizeof(lcd));
        pixels.resize(frontend::TOP_WIDTH * frontend::SCREEN_HEIGHT);
    }

    uint8_t *shm(uint32_t off) { return mem::ptr(shared->address + off); }

    // NSMB2-24 (teste 19): toda interrupcao entra na fila do jogo so com o codigo do jogo parado. A thread de
    // interrupcoes do jogo tira da fila com ldrex/strex no cabecalho (indice e contagem, 00118558-001185a4) e o strex
    // recompilado sempre "consegue": se o host grava a contagem entre os dois, a gravacao some. Com a fila GX paralela
    // (teste 18) o P3D vinha da thread GX com o jogo rodando e as vezes sumia assim: o jogo esperava por ele para
    // sempre (4 logs do console, quase sempre no mapa). O VBlank do timer tinha a mesma corrida, sem efeito visivel
    static void raise_cb(void *arg) { g_gsp->raise_now(Interrupt(uintptr_t(arg))); }
    void raise(Interrupt irq) { kernel::defer_quiet(raise_cb, (void *)uintptr_t(irq)); }

    // enfileira uma interrupcao para cada thread registrada e sinaliza o evento dela (com o jogo parado)
    void raise_now(Interrupt irq) {
        if (!shared->mapped) return;
        for (uint32_t t = 0; t < threads; t++) {
            uint8_t *q = shm(t * 0x40);
            uint8_t index = q[0], count = q[1];
            // VBlank ainda nao lido na fila: nao repete (so avisa de novo). Com a thread do jogo parada numa lista
            // longa (compilacao de shader, console lento), 0x34 VBlanks enchiam a fila e o P3D do fim da lista era
            // perdido: o jogo esperava por ele para sempre (PC, Etapa 5: travou na primeira lista)
            if (irq == PDC0 || irq == PDC1) {
                bool pending = false;
                for (uint8_t i = 0; i < count && i < 0x34 && !pending; i++) pending = q[0xC + (index + i) % 0x34] == irq;
                if (pending) {
                    vblanks_merged++;
                    if (events[t]) events[t]->signal();
                    continue;
                }
            }
            if (count >= 0x34) {
                q[2] = 1;  // perdida
                static int lost = 0;
                if (lost++ < 8) LOG("gsp: fila de interrupcoes cheia; interrupcao %d perdida", int(irq));
                continue;
            }
            q[0xC + (index + count) % 0x34] = uint8_t(irq);
            q[1] = uint8_t(count + 1);
            if (events[t]) events[t]->signal();
        }
    }

    // FrameBufferInfo: indice ativo, endereco esquerdo, endereco direito, passo, formato, indice mostrado
    void set_buffer(uint32_t screen, const uint32_t *info) {
        if (screen > 1) return;
        LOG_GPU("tela %u mostra %08x (passo %u, formato %u)", screen, info[1], info[3], info[4]);
        if (screen == 0 && lcd[0].addr != info[1]) frames_rendered++;
        lcd[screen].addr = info[1], lcd[screen].stride = info[3], lcd[screen].format = info[4];
    }

    // o jogo enfileira trocas de framebuffer na memoria compartilhada (0x200 + thread * 0x80, um bloco de 0x40
    // bytes por tela); o GSP aplica no VBlank
    void apply_swaps() {
        if (!shared->mapped || !threads) return;
        for (uint32_t screen = 0; screen < 2; screen++) {
            uint8_t *u = shm(0x200 + screen * 0x40);
            if (!u[1]) continue;
            uint32_t info[7];
            const uint8_t *src = u + 4 + (u[0] & 1) * 0x1C;
            for (int i = 0; i < 7; i++) info[i] = le32(src + 4 * i);
            set_buffer(screen, info);
            u[1] = 0;
        }
    }

    void report() {
        uint64_t now = os::now_ns();
        if (!fps_since) fps_since = now;
        if (++vblanks % 300) return;  // a cada ~5 s
        double seconds = double(now - fps_since) / 1e9;
        fps_since = now;
        if (seconds <= 0) return;
        pica::Timing t = pica::take_timing();
        LOG("fps: %.1f  (por segundo: comandos %.0f ms, vertices %.0f ms para %lld, raster %.0f ms, transferencias "
            "%.0f ms, %lld listas)",
            frames_rendered / seconds, t.commands / 1e6 / seconds, t.vertices / 1e6 / seconds,
            (long long)(t.vertex_count / seconds), t.raster / 1e6 / seconds, t.transfer / 1e6 / seconds,
            (long long)(t.lists / seconds));
        LOG("vertices: %.0f desenhos/s, preparo %.0f ms/s, sombreamento paralelo %.0f ms/s, %lld/s sombreados na GPU",
            t.draws / seconds, t.setup / 1e6 / seconds, t.shade / 1e6 / seconds, (long long)(t.gpu_vertices / seconds));
        LOG("registradores: %lld palavras/s (LUTs de iluminacao %lld, constantes do vertex shader %lld), gravacao dos "
            "desenhos %.0f ms/s",
            (long long)(t.words / seconds), (long long)(t.lut_words / seconds), (long long)(t.float_words / seconds),
            t.record / 1e6 / seconds);
        if (parallel) {
            LOG("fila GX paralela: %.0f comandos/s na fila, %.0f na hora; %u envios esperaram a fila (%.1f ms)",
                gx_queued / seconds, gx_inline / seconds, gx_waits, gx_wait_ns / 1e6);
            gx_queued = gx_inline = gx_waits = 0, gx_wait_ns = 0;
        }
        frames_rendered = 0;
        kernel::report_bursts(seconds);
        report_ipc(seconds);
        kernel::report_timers(seconds);
        LOG("audio: %.0f amostras decodificadas/s", audio::decoded_samples / seconds);
        audio::decoded_samples = 0;
        if (t.lists / seconds < 2) kernel::dump_threads();  // teste 08: o que cada thread do jogo espera quando para
        if (vblanks_merged) LOG("gsp: %u VBlanks juntados (fila do jogo atrasada)", vblanks_merged), vblanks_merged = 0;
        LOG("interrupcoes do GSP: %.0f/s na hora, %.0f/s na SVC seguinte (jogo rodando)", kernel::deferred_now / seconds,
            kernel::deferred_at_svc / seconds);
        kernel::deferred_now = kernel::deferred_at_svc = 0;
        if (pica::gpu::active()) pica::gpu::report(seconds);
    }

    void present() {
        report();
        static const int widths[2] = {frontend::TOP_WIDTH, frontend::BOTTOM_WIDTH};
        for (int screen = 0; screen < 2; screen++) {
            if (!lcd[screen].addr) continue;
            uint32_t id, row0;
            if (pica::gpu::active() && pica::gpu::lcd_source(lcd[screen].addr, lcd[screen].stride, &id, &row0)) {
                frontend::present_gpu(screen, id, row0, widths[screen]);  // a imagem fica na GPU
                continue;
            }
            pixels.resize(size_t(widths[screen]) * frontend::SCREEN_HEIGHT);
            pica::read_lcd(lcd[screen].addr, lcd[screen].stride, lcd[screen].format, widths[screen], &pixels[0]);
            frontend::present(screen, &pixels[0], widths[screen], frontend::SCREEN_HEIGHT);
        }
        frontend::vblank_done();
    }

    void start_vblank() {
        if (vblank_started) return;
        vblank_started = true;
        kernel::schedule_periodic(VBLANK_NS, std::function<void()>(VblankTick(this)));
    }

    // ---- comandos GX da fila na memoria compartilhada ----

    void memory_fill(uint32_t start, uint32_t value, uint32_t end, uint32_t control) {
        if (!start || end <= start) return;
        uint32_t width = (control >> 8) & 3;  // 0: 16 bits, 1/3: 24 bits, 2: 32 bits
        uint8_t *p = mem::ptr(vaddr(start)), *e = mem::ptr(vaddr(end));
        pica::vram_written(vaddr(start), end - start);  // Teste 14: antes e depois (ver RequestDma)
        if (width == 2) {
            for (; p + 4 <= e; p += 4) put32(p, value);
        } else if (width == 0) {
            for (; p + 2 <= e; p += 2) put16(p, value);
        } else {
            for (; p + 3 <= e; p += 3) {
                p[0] = uint8_t(value);
                p[1] = uint8_t(value >> 8);
                p[2] = uint8_t(value >> 16);
            }
        }
        pica::vram_written(vaddr(start), end - start);
    }

    // o trabalho da GPU roda com a trava do kernel solta, como a GPU real roda junto da CPU: esta thread continua a
    // atual do escalonador (nenhum outro codigo do jogo roda), mas os timers (audio, VBlank, entrada) mantem o ritmo
    static const int PICA_HW_THREAD = 4;  // nucleo 2, com os timers (4) e o audio (5), que quase so dormem

    // ---- Teste 18: fila GX paralela ----

    static void gx_main(void *arg) { ((Gsp *)arg)->gx_loop(); }

    void start_gx_thread() {
        parallel = hle::settings().parallel != 0 && pica::gpu::active();
        LOG("gsp: fila GX %s", parallel ? "paralela (thread propria, como a GPU do 3DS)" : "dentro da chamada do jogo");
        if (parallel) os::start_thread(gx_main, this, 256 * 1024, PICA_HW_THREAD, 0, "gpu GX");
    }

    // thread GX: um comando por vez, na ordem do jogo. A lista roda sem nenhuma trava; os outros comandos e as
    // interrupcoes com a trava do kernel, como antes (o VBlank e os servicos veem o mesmo estado)
    void gx_loop() {
        for (;;) {
            GxItem it;
            {
                os::Lock ql(q_lock);
                while (q.empty()) {
                    q_busy = false;
                    q_done.set();
                    ql.unlock();
                    diag::set("gx: esperando comando");
                    q_wake.wait(0xFFFFFFFFu);
                    ql.lock();
                }
                q_busy = true;
                std::swap(it.list, q.front().list);
                memcpy(it.c, q.front().c, sizeof(it.c));
                q.pop_front();
            }
            gx_lock.lock();
            if ((it.c[0] & 0xFF) == 0x01) {
                pica::run_command_list(it.c[1], it.c[2], it.list.empty() ? nullptr : &it.list[0]);
                gx_lock.unlock();
                diag::set("gx: esperando a trava do kernel");
                os::Lock lk(kernel::k().lock);
                raise(P3D);
            } else {
                diag::set("gx: esperando a trava do kernel");
                os::Lock lk(kernel::k().lock);
                gx_work(it.c);
                lk.unlock();
                gx_lock.unlock();
            }
            {
                os::Lock ql(q_lock);
                it.list.clear();
                if (it.list.capacity() && spare_lists.size() < 8) {
                    spare_lists.push_back(std::vector<uint8_t>());
                    std::swap(spare_lists.back(), it.list);
                }
            }
            q_done.set();
        }
    }

    // vem da SVC, com a trava do kernel. Sem nada na fila, os comandos que nao sao lista rodam na hora (como antes);
    // a lista, e tudo que vier atras dela, vai para a fila
    void submit(const uint32_t *c, os::Lock &lk) {
        uint32_t type = c[0] & 0xFF;
        {
            os::Lock ql(q_lock);
            if (type != 0x01 && q.empty() && !q_busy) {
                ql.unlock();
                gx_inline++;
                gx_lock.lock();  // livre: a thread GX esta parada e so a SVC (com a trava do kernel) enfileira
                gx_work(c);
                gx_lock.unlock();
                return;
            }
        }
        // limite: o jogo nao passa de 8 comandos na frente da GPU (espera sem segurar a trava nem a vez)
        bool full;
        {
            os::Lock ql(q_lock);
            full = q.size() >= 8;
        }
        if (full) {
            uint64_t t0 = os::now_ns();
            gx_waits++;
            kernel::Thread *self = kernel::current_thread();
            kernel::release_cpu();
            lk.unlock();
            diag::set("gsp: esperando a fila GX");
            for (;;) {
                {
                    os::Lock ql(q_lock);
                    if (q.size() < 8) break;
                }
                q_done.wait(50);
            }
            lk.lock();
            kernel::reacquire_cpu(lk, self);
            gx_wait_ns += os::now_ns() - t0;
        }
        os::Lock ql(q_lock);
        q.push_back(GxItem());
        GxItem &it = q.back();
        memcpy(it.c, c, sizeof(it.c));
        if (type == 0x01) {
            if (command_lists++ == 0) LOG("gsp: primeira lista de comandos da GPU (%08x, %#x bytes)", c[1], c[2]);
            uint32_t v = vaddr(c[1]), bytes = (c[2] / 4) * 4;
            if (bytes && bytes <= 0x100000 && mem::is_committed(mem::page_down(v)) &&
                mem::is_committed(mem::page_down(v + bytes - 1))) {
                if (!spare_lists.empty()) std::swap(it.list, spare_lists.back()), spare_lists.pop_back();
                it.list.resize(bytes);
                memcpy(&it.list[0], mem::ptr(v), bytes);
            }
        }
        gx_queued++;
        q_done.reset();
        q_wake.set();
    }

    // um comando GX que nao e lista (com a trava do kernel e a da GPU)
    void gx_work(const uint32_t *c) {
        diag::set("gsp: comando GX", c[0] & 0xFF);
        switch (c[0] & 0xFF) {
        case 0x00:  // RequestDma(origem, destino, tamanho)
            if (pica::gpu::active()) pica::gpu::before_cpu_read(c[1], c[3]);
            pica::vram_written(c[2], c[3]);
            memmove(mem::ptr(c[2]), mem::ptr(c[1]), c[3]);
            pica::vram_written(c[2], c[3]);
            raise(DMA);
            break;
        case 0x02:  // MemoryFill
            memory_fill(c[1], c[2], c[3], c[7] & 0xFFFF);
            memory_fill(c[4], c[5], c[6], c[7] >> 16);
            if (pica::gpu::active()) {
                pica::gpu::memory_filled(c[1], c[3], c[2], c[7] & 0xFFFF);
                pica::gpu::memory_filled(c[4], c[6], c[5], c[7] >> 16);
            }
            if (c[1]) raise(PSC0);
            if (c[4]) raise(PSC1);
            break;
        case 0x03:  // DisplayTransfer
            pica::display_transfer(c[1], c[2], c[3], c[4], c[5]);
            raise(PPF);
            break;
        case 0x04:  // TextureCopy
            pica::texture_copy(c[1], c[2], c[3], c[4], c[5], c[6]);
            raise(PPF);
            break;
        case 0x05:  // FlushCacheRegions
            break;
        default:
            LOG("gsp: comando GX desconhecido %#x", c[0] & 0xFF);
        }
    }

    void run_command(const uint32_t *c, os::Lock &lk) {
        if (parallel) {
            submit(c, lk);
            return;
        }
        // uma thread por vez dirige a GPU; esperar por ela nunca segura a trava do kernel
        if (!gx_lock.try_lock()) {
            lk.unlock();
            gx_lock.lock();
            lk.lock();
        }
        diag::set("gsp: comando GX", c[0] & 0xFF);
        switch (c[0] & 0xFF) {
        case 0x00:  // RequestDma(origem, destino, tamanho)
            if (pica::gpu::active()) pica::gpu::before_cpu_read(c[1], c[3]);
            // Teste 13: a textura da VRAM so e conferida de novo se algo a escreveu. Teste 14: carimbo antes e depois
            // da copia; so depois, a conferencia da thread do D3D no meio da copia via a pagina mudada sem carimbo
            pica::vram_written(c[2], c[3]);
            memmove(mem::ptr(c[2]), mem::ptr(c[1]), c[3]);
            pica::vram_written(c[2], c[3]);
            raise(DMA);
            break;
        case 0x01: {  // ProcessCommandList(endereco, tamanho, flags)
            if (command_lists++ == 0) LOG("gsp: primeira lista de comandos da GPU (%08x, %#x bytes)", c[1], c[2]);
            kernel::Thread *self = kernel::current_thread();
            kernel::release_cpu();
            lk.unlock();
            // Teste 12 (NSMB2-17): a lista roda na hardware thread 4 (nucleo 2), nao na 2 das threads do jogo. Com a
            // vez solta outra thread do jogo roda codigo; no mesmo hardware thread as duas se revezavam e o HW2
            // pedia mais de 100% (teste 11 no console: fase 1-1 a ~20 fps, "pica: desenho" ~80% do HW2)
            os::move_current_thread(PICA_HW_THREAD);
            pica::run_command_list(c[1], c[2]);
            os::move_current_thread(kernel::guest_hw_thread());
            diag::set("gsp: lista feita, esperando a trava");
            lk.lock();
            kernel::reacquire_cpu(lk, self);
            diag::set("gsp: lista feita");
            raise(P3D);
            break;
        }
        case 0x02:  // MemoryFill(inicio0, valor0, fim0, inicio1, valor1, fim1, controle)
            LOG_GPU("memory fill %08x-%08x = %08x, %08x-%08x = %08x", c[1], c[3], c[2], c[4], c[6], c[5]);
            memory_fill(c[1], c[2], c[3], c[7] & 0xFFFF);
            memory_fill(c[4], c[5], c[6], c[7] >> 16);
            if (pica::gpu::active()) {  // a GPU limpa as mesmas superficies
                pica::gpu::memory_filled(c[1], c[3], c[2], c[7] & 0xFFFF);
                pica::gpu::memory_filled(c[4], c[6], c[5], c[7] >> 16);
            }
            if (c[1]) raise(PSC0);
            if (c[4]) raise(PSC1);
            break;
        case 0x03:  // DisplayTransfer(entrada, saida, dimensoes de entrada, de saida, flags)
            pica::display_transfer(c[1], c[2], c[3], c[4], c[5]);
            raise(PPF);
            break;
        case 0x04:  // TextureCopy(entrada, saida, tamanho, linha/vao de entrada, de saida, flags)
            pica::texture_copy(c[1], c[2], c[3], c[4], c[5], c[6]);
            raise(PPF);
            break;
        case 0x05:  // FlushCacheRegions: sem caches aqui
            break;
        default:
            LOG("gsp: comando GX desconhecido %#x", c[0] & 0xFF);
        }
        gx_lock.unlock();
    }

    void process_queue(uint32_t thread, os::Lock &lk) {
        uint8_t *q = shm(0x800 + thread * 0x200);
        uint8_t index = q[0], count = q[1];
        for (uint8_t i = 0; i < count; i++) {
            uint32_t c[8];
            const uint8_t *src = q + 0x20 + ((index + i) % 15) * 0x20;
            for (int w = 0; w < 8; w++) c[w] = le32(src + 4 * w);
            run_command(c, lk);
        }
        q[0] = uint8_t((index + count) % 15);
        q[1] = 0;
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001: {  // WriteHWRegs(deslocamento, tamanho, dados num buffer estatico)
            uint32_t base = req.arg(0), size = req.arg(1), src = req.arg(3);
            LOG_GPU("WriteHWRegs %#x (%u bytes): %08x", base, size, mem::read32(src));
            for (uint32_t i = 0; i < size; i += 4) regs[REG_BASE + base + i] = mem::read32(src + i);
            req.reply(1, 0);
            break;
        }
        case 0x0002: {  // WriteHWRegsWithMask(deslocamento, tamanho, dados, mascara)
            uint32_t base = req.arg(0), size = req.arg(1), data = req.arg(3), mask = req.arg(5);
            for (uint32_t i = 0; i < size; i += 4) {
                uint32_t &r = regs[REG_BASE + base + i], m = mem::read32(mask + i);
                r = (r & ~m) | (mem::read32(data + i) & m);
            }
            req.reply(1, 0);
            break;
        }
        case 0x0004: {  // ReadHWRegs(deslocamento, tamanho) -> buffer estatico
            uint32_t base = req.arg(0), size = std::min<uint32_t>(req.arg(1), 0x80);
            uint8_t data[0x80];
            memset(data, 0, sizeof(data));
            for (uint32_t i = 0; i + 4 <= size; i += 4) put32(data + i, regs[REG_BASE + base + i]);
            Request::Response r = req.reply(1, 2);
            req.push_static_buffer(r, 0, data, size);
            break;
        }
        case 0x0005:  // SetBufferSwap(tela, informacao do framebuffer)
            set_buffer(req.arg(0), &req.in[2]);
            req.reply(1, 0);
            break;
        case 0x0008:  // FlushDataCache(endereco, tamanho, processo)
        case 0x0009:  // InvalidateDataCache
        case 0x000A:  // RegisterInterruptEvents
        case 0x000B:  // SetLcdForceBlack
        case 0x0010:  // SetAxiConfigQoSMode
        case 0x0014:  // UnregisterInterruptRelayQueue
        case 0x0016:  // AcquireRight
        case 0x0017:  // ReleaseRight
        case 0x0019:  // SaveVramSysArea
        case 0x001A:  // RestoreVramSysArea
        case 0x001E:  // SetLedForceOff
        case 0x001F:  // SetInternalPriorities
            req.reply(1, 0);
            break;
        case 0x000C:  // TriggerCmdReqQueue
            for (uint32_t t = 0; t < threads; t++) process_queue(t, *req.lock);
            req.reply(1, 0);
            break;
        case 0x0013: {  // RegisterInterruptRelayQueue(flags, evento) -> indice da thread, memoria compartilhada
            uint32_t t = threads < 4 ? threads++ : 3;
            events[t] = kernel::get<kernel::Event>(req.arg(2));
            Request::Response r = req.reply(2, 2, RESULT_FIRST_INIT);
            r.push(t);
            r.push_handle(kernel::add_handle(shared));
            if (!vblank_started) start_gx_thread();
            start_vblank();
            break;
        }
        case 0x0018: {  // ImportDisplayCaptureInfo -> por tela: esquerdo, direito, formato, passo
            Request::Response r = req.reply(9, 0);
            for (int i = 0; i < 2; i++) {
                r.push(lcd[i].addr);
                r.push(lcd[i].addr);
                r.push(lcd[i].format);
                r.push(lcd[i].stride);
            }
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

void VblankTick::operator()() const {
    uint64_t t0 = os::now_ns();
    self->apply_swaps();
    self->present();
    self->raise(PDC0);
    self->raise(PDC1);
    kernel::cost_vblank.add(os::now_ns() - t0);
}

}  // namespace

void register_gsp() { register_service("gsp::Gpu", std::make_shared<Gsp>()); }

}  // namespace hle
