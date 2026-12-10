// dsp::DSP: o servico do DSP de audio: carga do componente, eventos de interrupcao, pipes e o relogio dos quadros de
// audio. A cada quadro o HLE do firmware (audio/) mistura as vozes do jogo e manda para a saida. Portado de
// runtime/src/hle/dsp.cpp do Clockwork (MIT, (c) 2026 watchmakerers).
#include "service.h"
#include "../audio/dsp_hle.h"
#include "../core/diag.h"
#include "../core/log.h"
#include "../kernel/kernel.h"
#include "../core/os.h"

namespace hle {
namespace {

const uint32_t DSP_RAM = 0x1FF00000;
const uint32_t DSP_RAM_SIZE = 0x80000;
const uint64_t FRAME_NS = uint64_t(audio::SAMPLES_PER_FRAME) * 1000000000ull / audio::SAMPLE_RATE;
const uint32_t PIPE_AUDIO = 2;

// enderecos de palavra do DSP das estruturas compartilhadas, como o firmware informa na inicializacao: contador
// de quadro, configuracoes e estados das vozes, coeficientes ADPCM, configuracao e estado do DSP, amostras finais,
// mixagem intermediaria, compressor, depuracao e cinco blocos desconhecidos
const uint16_t STRUCT_ADDRESSES[15] = {0xBFFF, 0x9E92, 0x8680, 0xA792, 0x9430, 0x8400, 0x8540, 0x9492,
                                       0x8710, 0x8410, 0xA912, 0xAA12, 0xAAD2, 0xAC52, 0xAC5C};

struct Dsp : Service {
    std::shared_ptr<kernel::Event> semaphore_event;
    std::map<uint64_t, std::shared_ptr<kernel::Event> > interrupts;  // (tipo << 32) | canal
    std::map<uint32_t, std::deque<uint8_t> > pipes;                   // dados DSP -> aplicacao
    bool running, clock_started;

    Dsp() : Service("dsp::DSP"), running(false), clock_started(false) {
        semaphore_event = std::make_shared<kernel::Event>(kernel::RESET_ONESHOT, "DSP semaphore");
    }

    void signal(uint32_t type, uint32_t channel) {
        std::map<uint64_t, std::shared_ptr<kernel::Event> >::iterator it =
            interrupts.find((uint64_t(type) << 32) | channel);
        if (it != interrupts.end() && it->second) it->second->signal();
    }

    // Teste 09: os quadros de audio rodam numa thread do host propria (como o DSP de verdade, que trabalha em paralelo
    // com a CPU). Antes eram um timer periodico: a mixagem das 24 vozes rodava com a trava presa e, no Xenon, ocupava
    // a thread dos timers o tempo todo; as threads do jogo ficavam esperando a trava e o jogo quase parava depois do
    // "novo jogo" (teste 08 no console: "timers: executando 100%").
    // Teste 11 (NSMB2-16): ler a configuracao e gravar o estado das vozes na RAM do DSP so com o jogo parado
    // (kernel::run_quiet: nenhum codigo do jogo rodando), como no 3DS o jogo so ve a RAM do DSP entre dois quadros; so
    // a mixagem roda em paralelo. Sem isso (teste 09/10) a thread de som do jogo lia o estado das vozes no meio da
    // gravacao, reaproveitava buffers ainda na fila de uma voz e a fila virava um circulo: congelamento.
    os::Mutex audio_lock;  // audio::tick_*/reset e o "running"; ordem: trava do kernel antes desta

    struct Phase {
        Dsp *self;
        bool ran;
        uint64_t ns;
    };
    static void quiet_in(void *p) {  // com o jogo parado
        Phase *ph = (Phase *)p;
        os::Lock a(ph->self->audio_lock);
        ph->ran = ph->self->running;
        if (!ph->ran) return;
        uint64_t t = os::now_ns();
        audio::tick_in();
        ph->ns += os::now_ns() - t;
    }
    static void quiet_out(void *p) {  // com o jogo parado
        Phase *ph = (Phase *)p;
        os::Lock a(ph->self->audio_lock);
        if (!ph->self->running) return;
        uint64_t t = os::now_ns();
        audio::tick_out();
        ph->self->signal(2, PIPE_AUDIO);  // interrupcao de "pipe" no pipe de audio a cada quadro
        ph->ns += os::now_ns() - t;
    }

    static void audio_thread(void *p) {
        Dsp *self = (Dsp *)p;
        uint64_t due = os::now_ns() + FRAME_NS;
        for (;;) {
            uint64_t now = os::now_ns();
            if (now < due) {
                uint32_t ms = uint32_t((due - now) / 1000000ull);
                diag::set("audio: esperando o quadro", ms);
                os::sleep_ms(ms ? ms : 1);
                continue;
            }
            due += FRAME_NS;
            if (now > due + 8 * FRAME_NS) due = now + FRAME_NS;  // muito atrasado: nao tenta recuperar tudo
            Phase ph = {self, false, 0};
            diag::set("audio: esperando o jogo parar (configuracao)");
            kernel::run_quiet(quiet_in, &ph);
            if (!ph.ran) continue;
            {
                os::Lock a(self->audio_lock);
                diag::set("audio: misturando");
                uint64_t t = os::now_ns();
                audio::tick_mix();
                ph.ns += os::now_ns() - t;
            }
            diag::set("audio: esperando o jogo parar (estado)");
            kernel::run_quiet(quiet_out, &ph);
            kernel::cost_audio.add(ph.ns);
        }
    }

    void start_clock() {
        if (clock_started) return;
        clock_started = true;
#if defined(_XBOX)
        // hardware thread 5 (nucleo 2, com o XAudio2): longe das threads do jogo (2) e dos timers (4)
        os::start_thread(audio_thread, this, 256 * 1024, 5, THREAD_PRIORITY_ABOVE_NORMAL, "audio do DSP");
#elif defined(_PS3)
        os::start_thread(audio_thread, this, 256 * 1024, -1, 0, "audio do DSP");
#else
        os::start_thread(audio_thread, this, 256 * 1024, -1, THREAD_PRIORITY_ABOVE_NORMAL, "audio do DSP");
#endif
    }

    void write_audio_pipe(uint32_t src, uint32_t size) {
        // o primeiro byte muda o estado: 0 inicializar, 1 desligar, 2 acordar, 3 dormir
        uint8_t state = size ? mem::ptr(src)[0] : 0xFF;
        if (state == 0 || state == 2) {
            std::deque<uint8_t> &pipe = pipes[PIPE_AUDIO];
            pipe.clear();
            pipe.push_back(15);
            pipe.push_back(0);
            for (int i = 0; i < 15; i++) {
                pipe.push_back(uint8_t(STRUCT_ADDRESSES[i]));
                pipe.push_back(uint8_t(STRUCT_ADDRESSES[i] >> 8));
            }
            {
                os::Lock a(audio_lock);
                if (state == 0) audio::reset();
                running = true;
            }
            LOG("dsp: audio %s", state == 0 ? "inicializado" : "acordado");
            signal(2, PIPE_AUDIO);
        } else if (state == 1 || state == 3) {
            os::Lock a(audio_lock);
            running = false;
        }
    }

    void handle(Request &req) override {
        switch (req.id()) {
        case 0x0001: {  // RecvData(registrador) -> valor; 1 = DSP pronto
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        case 0x0002:    // RecvDataIsReady
        case 0x0004: {  // SendDataIsEmpty
            Request::Response r = req.reply(2, 0);
            r.push(1);
            break;
        }
        case 0x0003:  // SendData
        case 0x0007:  // SetSemaphore
        case 0x0012:  // UnloadComponent
        case 0x0013:  // FlushDataCache
        case 0x0014:  // InvalidateDataCache
        case 0x0017:  // SetSemaphoreMask
        case 0x0021:  // ForceHeadphoneOut
            req.reply(1, 0);
            break;
        case 0x000C: {  // ConvertProcessAddressFromDspDram(endereco do DSP)
            Request::Response r = req.reply(2, 0);
            r.push((req.arg(0) << 1) + DSP_RAM + 0x40000);
            break;
        }
        case 0x000D:  // WriteProcessPipe(canal, tamanho, buffer)
            if (req.arg(0) == PIPE_AUDIO) write_audio_pipe(req.arg(3), req.arg(1));
            req.reply(1, 0);
            break;
        case 0x000E:    // ReadPipe(canal, par, tamanho)
        case 0x0010: {  // ReadPipeIfPossible(canal, par, tamanho) -> lidos, buffer estatico
            std::deque<uint8_t> &pipe = pipes[req.arg(0)];
            uint32_t want = std::min<uint32_t>(req.arg(2) & 0xFFFF, 0x100);
            uint8_t buf[0x100];
            uint32_t n = std::min<uint32_t>(want, uint32_t(pipe.size()));
            for (uint32_t i = 0; i < n; i++) {
                buf[i] = pipe.front();
                pipe.pop_front();
            }
            bool if_possible = req.id() == 0x0010;
            Request::Response r = req.reply(if_possible ? 2 : 1, 2);
            if (if_possible) r.push(n);
            req.push_static_buffer(r, 0, buf, n);
            break;
        }
        case 0x0011: {  // LoadComponent(tamanho, mascara de programa, de dados, buffer) -> carregado
            uint32_t desc = req.arg(3), addr = req.arg(4);
            Request::Response r = req.reply(2, 2);
            r.push(1);
            r.push(desc);
            r.push(addr);
            break;
        }
        case 0x0015:  // RegisterInterruptEvents(interrupcao, canal, evento)
            interrupts[(uint64_t(req.arg(0)) << 32) | req.arg(1)] = kernel::get<kernel::Event>(req.arg(3));
            start_clock();
            req.reply(1, 0);
            break;
        case 0x0016: {  // GetSemaphoreEventHandle
            Request::Response r = req.reply(1, 2);
            r.push_handle(kernel::add_handle(semaphore_event));
            break;
        }
        case 0x001F: {  // GetHeadphoneStatus
            Request::Response r = req.reply(2, 0);
            r.push(0);
            break;
        }
        default:
            unimplemented(*this, req);
        }
    }
};

}  // namespace

void register_dsp() {
    mem::commit(DSP_RAM, DSP_RAM_SIZE);
    register_service("dsp::DSP", std::make_shared<Dsp>());
}

}  // namespace hle
