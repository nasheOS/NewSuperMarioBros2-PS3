// Frontend de verificacao no PC (sem janela): grava as telas em BMP em VBlanks escolhidos, aperta botoes por um
// roteiro e conta o audio. Serve para comparar com o NSMB2 Recompiled e com o Citra antes de ir ao Xbox 360.
//
// Variaveis de ambiente:
//   NSMB2_CAPTURE=60,120,600        VBlanks em que grava captures\vblank_<n>.bmp (as duas telas, 400x480)
//   NSMB2_CAPTURE_EVERY=300         grava a cada N VBlanks
//   NSMB2_INPUT=600-610:A,900-905:START,1000-1006:@160x200   botoes (ou toque em x,y da tela de baixo)
//                                   apertados em intervalos de VBlanks
//   NSMB2_EXIT_AT=1800              encerra (com o log gravado) nesse VBlank
//   NSMB2_WAV=saida.wav             grava o audio do DSP
#if !defined(_XBOX)
#include "frontend.h"
#include "../core/log.h"
#include "../core/os.h"
#include "../hle/service.h"
#include "../video/gpu.h"
#include <d3d9.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "d3d9.lib")

namespace frontend {
namespace {

os::Mutex lock;
std::vector<uint32_t> screens[2];
int widths[2] = {TOP_WIDTH, BOTTOM_WIDTH};
volatile LONG vblank = 0;
std::set<long> capture_at;
long capture_every = 0, exit_at = 0;
std::string capture_dir;

struct Press {
    long from, to;
    uint32_t buttons;
    bool touch;
    uint16_t x, y;
};
std::vector<Press> script;

FILE *wav = nullptr;
uint64_t audio_frames = 0;
IDirect3DDevice9 *device = nullptr;
struct GpuSrc {
    bool on;
    uint32_t id, row0;
    int width;
};
GpuSrc gpu_src[2];

// caminho de GPU no PC: um dispositivo D3D9 numa janela oculta, so para desenhar e devolver as imagens
void init_gpu() {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "nsmb2_gpu";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA("nsmb2_gpu", "nsmb2", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.hDeviceWindow = hwnd;
    HRESULT hr = d3d ? d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                         D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &device)
                     : E_FAIL;
    if (FAILED(hr) || !pica::gpu::init(device)) {
        LOG("frontend PC: D3D9 indisponivel (%08X); desenho por software", (unsigned)hr);
        device = nullptr;
    }
}

uint32_t button_of(const std::string &name) {
    static const struct {
        const char *name;
        uint32_t bit;
    } NAMES[] = {{"A", BTN_A},         {"B", BTN_B},         {"X", BTN_X},       {"Y", BTN_Y},         {"L", BTN_L},
                 {"R", BTN_R},         {"START", BTN_START}, {"SELECT", BTN_SELECT}, {"UP", BTN_UP},   {"DOWN", BTN_DOWN},
                 {"LEFT", BTN_LEFT},   {"RIGHT", BTN_RIGHT}, {"ZL", BTN_ZL},     {"ZR", BTN_ZR}};
    for (size_t i = 0; i < COUNT_OF(NAMES); i++)
        if (name == NAMES[i].name) return NAMES[i].bit;
    LOG("frontend: botao desconhecido no roteiro: %s", name.c_str());
    return 0;
}

std::vector<std::string> split(const std::string &s, char sep) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= s.size()) {
        size_t end = s.find(sep, at);
        if (end == std::string::npos) end = s.size();
        if (end > at) out.push_back(s.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

void write_bmp(const std::string &path) {
    const int W = TOP_WIDTH, H = SCREEN_HEIGHT * 2;
    std::vector<uint8_t> file(54 + W * H * 4, 0);
    uint8_t *h = &file[0];
    h[0] = 'B', h[1] = 'M';
    put32(h + 2, uint32_t(file.size()));
    put32(h + 10, 54);
    put32(h + 14, 40);
    put32(h + 18, W);
    put32(h + 22, uint32_t(-H));  // de cima para baixo
    put16(h + 26, 1);
    put16(h + 28, 32);
    uint32_t *px = (uint32_t *)(h + 54);
    os::Lock lk(lock);
    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        if (!screens[0].empty())
            for (int x = 0; x < TOP_WIDTH; x++) px[y * W + x] = screens[0][size_t(y) * TOP_WIDTH + x];
        if (!screens[1].empty())
            for (int x = 0; x < BOTTOM_WIDTH; x++)
                px[(y + SCREEN_HEIGHT) * W + x + (TOP_WIDTH - BOTTOM_WIDTH) / 2] = screens[1][size_t(y) * BOTTOM_WIDTH + x];
    }
    lk.unlock();
    os::write_file(path, &file[0], file.size());
}

void finish_wav() {
    if (!wav) return;
    uint32_t data = uint32_t(audio_frames * 4);
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4);
    put32(hdr + 4, 36 + data);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    put32(hdr + 16, 16);
    put16(hdr + 20, 1);
    put16(hdr + 22, 2);
    put32(hdr + 24, 32728);
    put32(hdr + 28, 32728 * 4);
    put16(hdr + 32, 4);
    put16(hdr + 34, 16);
    memcpy(hdr + 36, "data", 4);
    put32(hdr + 40, data);
    fseek(wav, 0, SEEK_SET);
    fwrite(hdr, 1, 44, wav);
    fclose(wav);
    wav = nullptr;
}

}  // namespace

void init() {
    const char *c = getenv("NSMB2_CAPTURE");
    if (c) {
        std::vector<std::string> parts = split(c, ',');
        for (size_t i = 0; i < parts.size(); i++) capture_at.insert(atol(parts[i].c_str()));
    }
    const char *every = getenv("NSMB2_CAPTURE_EVERY");
    if (every) capture_every = atol(every);
    const char *ex = getenv("NSMB2_EXIT_AT");
    if (ex) exit_at = atol(ex);
    const char *in = getenv("NSMB2_INPUT");
    if (in) {
        std::vector<std::string> items = split(in, ',');
        for (size_t i = 0; i < items.size(); i++) {
            size_t colon = items[i].find(':');
            if (colon == std::string::npos) continue;
            std::string range = items[i].substr(0, colon);
            Press p;
            size_t dash = range.find('-');
            p.from = atol(range.c_str());
            p.to = dash == std::string::npos ? p.from : atol(range.c_str() + dash + 1);
            p.buttons = 0;
            p.touch = false;
            p.x = p.y = 0;
            std::vector<std::string> names = split(items[i].substr(colon + 1), '+');
            for (size_t n = 0; n < names.size(); n++) {
                if (names[n][0] == '@') {  // toque: @x x y
                    size_t sep = names[n].find('x', 1);
                    p.touch = sep != std::string::npos;
                    p.x = uint16_t(atoi(names[n].c_str() + 1));
                    p.y = uint16_t(p.touch ? atoi(names[n].c_str() + sep + 1) : 0);
                } else {
                    p.buttons |= button_of(names[n]);
                }
            }
            script.push_back(p);
        }
    }
    capture_dir = os::join(os::data_dir(), "captures");
    if (!capture_at.empty() || capture_every) os::make_dirs(capture_dir);
    const char *w = getenv("NSMB2_WAV");
    if (w) {
        wav = fopen(w, "wb");
        if (wav) {
            uint8_t zero[44] = {0};
            fwrite(zero, 1, 44, wav);
        }
    }
    if (hle::settings().renderer) init_gpu();
    LOG("frontend PC: %u capturas marcadas, a cada %ld, %u apertos no roteiro, sair em %ld", unsigned(capture_at.size()),
        capture_every, unsigned(script.size()), exit_at);
}

void run_loop() {
    // no PC o VBlank grava as capturas e encerra o teste; esta thread so atende a GPU
    for (;;) {
        if (!device) {
            os::sleep_ms(1000);
            continue;
        }
        WaitForSingleObject(pica::gpu::work_event(), 100);
        pica::gpu::service();
    }
}

Input input() {
    Input in;
    long now = vblank;
    for (size_t i = 0; i < script.size(); i++) {
        if (now < script[i].from || now > script[i].to) continue;
        in.buttons |= script[i].buttons;
        if (script[i].touch) in.touching = true, in.touch_x = script[i].x, in.touch_y = script[i].y;
    }
    return in;
}

void present(int screen, const uint32_t *argb, int width, int height) {
    if (screen < 0 || screen > 1 || width != widths[screen] || height != SCREEN_HEIGHT) return;
    os::Lock lk(lock);
    screens[screen].assign(argb, argb + size_t(width) * height);
    gpu_src[screen].on = false;
}

void present_gpu(int screen, uint32_t id, uint32_t row0, int width) {
    if (screen < 0 || screen > 1) return;
    os::Lock lk(lock);
    gpu_src[screen].on = true, gpu_src[screen].id = id, gpu_src[screen].row0 = row0, gpu_src[screen].width = width;
}

void vblank_done() {
    long n = InterlockedIncrement(&vblank);
    if (capture_at.count(n) || (capture_every && n % capture_every == 0)) {
        for (int s = 0; s < 2; s++) {  // telas que estao so na GPU: le a imagem para a captura
            GpuSrc g;
            {
                os::Lock lk(lock);
                g = gpu_src[s];
            }
            if (!g.on) continue;
            std::vector<uint32_t> img(size_t(g.width) * SCREEN_HEIGHT);
            pica::gpu::read_lcd(g.id, g.row0, g.width, &img[0]);
            os::Lock lk(lock);
            screens[s].swap(img);
        }
        char name[64];
        _snprintf(name, sizeof(name), "vblank_%06ld.bmp", n);
        write_bmp(os::join(capture_dir, name));
        LOG("frontend: captura %s", name);
    }
    if (n % 600 == 0) LOG("frontend: VBlank %ld, %llu quadros de audio", n, (unsigned long long)audio_frames);
    if (exit_at && n >= exit_at) {
        LOG("frontend: fim do teste no VBlank %ld", n);
        finish_wav();
        log_flush();
        ExitProcess(0);
    }
}

void play_audio(const int16_t *samples, int frames) {
    audio_frames += frames;
    if (wav) fwrite(samples, 4, frames, wav);
}

}  // namespace frontend
#endif
