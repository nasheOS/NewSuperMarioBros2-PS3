// Frontend do Xbox 360: as duas telas do 3DS em 1280x720 (D3D9), o controle (XInput) e o som (XAudio2).
//
// Base testada no console pela sonda 0.3/0.4 (Etapa 2.3): D3D9 1280x720 com Present no VBlank, shaders HLSL
// compilados em execucao (D3DXCompileShader), XAudio2 a 32728 Hz, XInput; quad sem culling (licao da sonda 0.4:
// o D3D9 descarta o sentido anti-horario por padrao).
//
// Layouts (Documentation\ADAPTACAO_TELAS_E_TOUCH.md, T5; R3 alterna):
//   Lado a lado  tela de cima 2x (800x480) + de baixo 1,5x (480x360)        <- padrao deste teste (menus de toque)
//   Integrado    tela de cima 3x (1200x720) + de baixo 0,75x semitransparente no canto inferior direito
//   PiP          tela de cima 3x + de baixo 1x opaca no canto inferior direito
//   So cima      tela de cima 3x; a de baixo aparece com LT (modo toque) ou L3
// Controles (Documentation\CONTROLES_XBOX360.md): por letra (A=A, B=B, X=X, Y=Y), LB/RB = L/R, analogico esquerdo =
// Circle Pad, D-pad, Start, Back = Select. LT segurado = modo toque: cursor no analogico direito, A toca.
// L3 segurado = tela de baixo em tela cheia.
#if defined(_XBOX)
#include "../core/diag.h"
#include "frontend.h"
#include "../core/log.h"
#include "../core/os.h"
#include "../hle/service.h"
#include "../video/gpu.h"
#include <xaudio2.h>
#include <d3dx9.h>
#include <math.h>

namespace frontend {
namespace {

enum Layout { LAYOUT_SIDE = 0, LAYOUT_INTEGRATED, LAYOUT_PIP, LAYOUT_TOP_ONLY, LAYOUT_COUNT };
const char *LAYOUT_NAMES[LAYOUT_COUNT] = {"lado a lado", "integrado", "PiP", "so cima"};

IDirect3DDevice9 *dev = nullptr;
IDirect3DSurface9 *backbuffer = nullptr;
HANDLE vblank_event = NULL;  // sinalizado no VBlank real da TV (SetVerticalBlankCallback)
bool gpu_on = false;
IDirect3DVertexShader9 *vshader = nullptr;
IDirect3DPixelShader9 *pshader = nullptr;
IDirect3DVertexDeclaration9 *decl = nullptr;
IDirect3DTexture9 *textures[2][2];  // [tela][buffer]: a CPU grava num enquanto a GPU le o outro
int current_buffer[2] = {0, 0};
bool has_frame[2] = {false, false};

// quadros entregues pelo VBlank (thread dos timers) e copiados aqui pelo laco de imagem
os::Mutex *frame_lock = nullptr;
std::vector<uint32_t> pending[2], staging[2];
bool pending_new[2] = {false, false};
// telas que vem direto de uma imagem da GPU (Etapa 4): id da imagem, linha inicial, largura
struct GpuSrc {
    bool on;
    uint32_t id, row0;
    int width;
};
GpuSrc gpu_src[2], src_now[2];
IDirect3DTexture9 *white = nullptr;
float bottom_rect[4] = {0, 0, 0, 0};

// entrada calculada no laco de imagem, lida pelo HID em outra thread
os::Mutex *input_lock = nullptr;
Input current_input;
int layout = LAYOUT_SIDE;
bool touch_mode = false, show_bottom = false;
float cursor_x = 160.0f, cursor_y = 120.0f;
WORD previous_buttons = 0;

volatile LONG fatal_flag = 0;

// audio: blocos de 1600 quadros (~49 ms) numa fila do XAudio2
IXAudio2 *xa = nullptr;
IXAudio2MasteringVoice *master = nullptr;
IXAudio2SourceVoice *source = nullptr;
const int CHUNK_FRAMES = 1600, CHUNKS = 10, MAX_QUEUED = 6;
int16_t *chunks = nullptr;
int chunk_fill = 0, chunk_next = 0;
uint64_t audio_dropped = 0, audio_submitted = 0;

const char VS_SRC[] =
    "struct I { float2 p : POSITION; float2 t : TEXCOORD0; };\n"
    "struct O { float4 p : POSITION; float2 t : TEXCOORD0; };\n"
    "O main(I i) { O o; o.p = float4(i.p, 0, 1); o.t = i.t; return o; }\n";
const char PS_SRC[] =
    "sampler s : register(s0);\n"
    "float4 k : register(c0);\n"
    "float4 main(float2 t : TEXCOORD0) : COLOR0 { return tex2D(s, t) * k; }\n";

struct Vtx {
    float x, y, u, v;
};

bool compile(const char *src, const char *profile, LPD3DXBUFFER *out) {
    LPD3DXBUFFER err = NULL;
    HRESULT hr = D3DXCompileShader(src, (UINT)strlen(src), NULL, NULL, "main", profile, 0, out, &err, NULL);
    if (FAILED(hr)) LOG("frontend: shader %s falhou: %08X %s", profile, (unsigned)hr, err ? (const char *)err->GetBufferPointer() : "");
    if (err) err->Release();
    return SUCCEEDED(hr);
}

void WINAPI on_vblank(D3DVBLANKDATA *) { SetEvent(vblank_event); }

void on_fatal(const char *message) {
    (void)message;
    InterlockedExchange(&fatal_flag, 1);
}

void init_video() {
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp;
    ZeroMemory(&pp, sizeof(pp));
    pp.BackBufferWidth = 1280;
    pp.BackBufferHeight = 720;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.EnableAutoDepthStencil = FALSE;
    // imediato: o Present e chamado logo depois do VBlank real (SetVerticalBlankCallback), entao a troca cai no
    // intervalo do VBlank sem rasgar; com INTERVAL_ONE a thread do D3D ficava presa ~16 ms por quadro (teste 03b)
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    HRESULT hr = d3d ? d3d->CreateDevice(0, D3DDEVTYPE_HAL, NULL, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev) : E_FAIL;
    if (FAILED(hr)) fatal("D3D: CreateDevice falhou (%08X)", (unsigned)hr);
    LPD3DXBUFFER vs = NULL, ps = NULL;
    if (!compile(VS_SRC, "vs_3_0", &vs) || !compile(PS_SRC, "ps_3_0", &ps)) fatal("D3D: shaders do frontend nao compilaram");
    dev->CreateVertexShader((const DWORD *)vs->GetBufferPointer(), &vshader);
    dev->CreatePixelShader((const DWORD *)ps->GetBufferPointer(), &pshader);
    vs->Release();
    ps->Release();
    D3DVERTEXELEMENT9 elements[] = {{0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                                    {0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
                                    D3DDECL_END()};
    dev->CreateVertexDeclaration(elements, &decl);
    static const int widths[2] = {TOP_WIDTH, BOTTOM_WIDTH};
    for (int s = 0; s < 2; s++)
        for (int b = 0; b < 2; b++)
            if (FAILED(dev->CreateTexture(widths[s], SCREEN_HEIGHT, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &textures[s][b], NULL)))
                fatal("D3D: textura da tela %d nao foi criada", s);
    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backbuffer);
    if (SUCCEEDED(dev->CreateTexture(8, 8, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &white, NULL))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(white->LockRect(0, &lr, NULL, 0))) {
            for (int yy = 0; yy < 8; yy++)
                for (int xx = 0; xx < 8; xx++) ((uint32_t *)((uint8_t *)lr.pBits + yy * lr.Pitch))[xx] = 0xFFFFFFFFu;
            white->UnlockRect(0);
        }
    }
    vblank_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    dev->SetVerticalBlankCallback(on_vblank);
    LOG("frontend: D3D9 1280x720 pronto, layout %s", LAYOUT_NAMES[layout]);
}

void init_audio() {
    HRESULT hr = XAudio2Create(&xa, 0, XboxThread5);
    if (SUCCEEDED(hr)) hr = xa->CreateMasteringVoice(&master, XAUDIO2_DEFAULT_CHANNELS, XAUDIO2_DEFAULT_SAMPLERATE, 0, 0, NULL);
    WAVEFORMATEX f;
    ZeroMemory(&f, sizeof(f));
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = 32728;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = 32728 * 4;
    if (SUCCEEDED(hr)) hr = xa->CreateSourceVoice(&source, &f, 0, 2.0f, NULL, NULL, NULL);
    if (FAILED(hr)) {
        LOG("frontend: XAudio2 indisponivel (%08X); jogo sem som", (unsigned)hr);
        source = nullptr;
        return;
    }
    source->SetVolume(float(hle::settings().volume) / 100.0f);
    source->Start(0, 0);
    chunks = new int16_t[CHUNKS * CHUNK_FRAMES * 2];
    LOG("frontend: XAudio2 32728 Hz estereo, volume %d", hle::settings().volume);
}

// ---- entrada ----

int16_t stick_to_circle(SHORT x, SHORT y, int16_t *out_y) {
    const float DEAD = 7849.0f, MAX = 32767.0f;
    float fx = float(x), fy = float(y);
    float mag = sqrtf(fx * fx + fy * fy);
    if (mag <= DEAD) {
        *out_y = 0;
        return 0;
    }
    float scale = (fminf_(mag, MAX) - DEAD) / (MAX - DEAD) * 156.0f / mag;
    *out_y = int16_t(fy * scale);
    return int16_t(fx * scale);
}

// roteiro de teste (game:\nsmb2_roteiro.txt, mesmo formato do NSMB2_INPUT do PC): "300-306:@160x190,700-706:A"
// conta apresentacoes (60 por segundo); so para testes automaticos no Xenia
struct Press {
    long from, to;
    uint32_t buttons;
    bool touch;
    uint16_t x, y;
};
std::vector<Press> script;
long script_clock = 0;

void load_script() {
    std::vector<uint8_t> raw;
    std::string path = os::join(os::data_dir(), "nsmb2_roteiro.txt");
    if (!os::exists(path)) {
        LOG("frontend: sem roteiro em %s", path.c_str());
        return;
    }
    if (!os::read_file(path, raw) || raw.empty()) {
        LOG("frontend: roteiro %s ilegivel (erro %u)", path.c_str(), (unsigned)GetLastError());
        return;
    }
    std::string text(raw.begin(), raw.end());
    static const struct {
        const char *name;
        uint32_t bit;
    } NAMES[] = {{"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"L", BTN_L}, {"R", BTN_R}, {"START", BTN_START},
                 {"SELECT", BTN_SELECT}, {"UP", BTN_UP}, {"DOWN", BTN_DOWN}, {"LEFT", BTN_LEFT}, {"RIGHT", BTN_RIGHT}};
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find_first_of(",\r\n", at);
        if (end == std::string::npos) end = text.size();
        std::string item = text.substr(at, end - at);
        at = end + 1;
        size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        Press p;
        memset(&p, 0, sizeof(p));
        p.from = atol(item.c_str());
        size_t dash = item.find('-');
        p.to = dash != std::string::npos && dash < colon ? atol(item.c_str() + dash + 1) : p.from;
        std::string what = item.substr(colon + 1);
        if (!what.empty() && what[0] == '@') {
            size_t sep = what.find('x', 1);
            p.touch = sep != std::string::npos;
            p.x = uint16_t(atoi(what.c_str() + 1));
            p.y = uint16_t(p.touch ? atoi(what.c_str() + sep + 1) : 0);
        } else {
            for (size_t n = 0; n < COUNT_OF(NAMES); n++)
                if (what == NAMES[n].name) p.buttons |= NAMES[n].bit;
        }
        script.push_back(p);
    }
    LOG("frontend: roteiro de teste com %u passos", unsigned(script.size()));
}

void poll_input() {
    XINPUT_STATE st;
    ZeroMemory(&st, sizeof(st));
    Input in;
    script_clock++;
    if (!script.empty()) {
        for (size_t i = 0; i < script.size(); i++) {
            if (script_clock < script[i].from || script_clock > script[i].to) continue;
            in.buttons |= script[i].buttons;
            if (script[i].touch) in.touching = true, in.touch_x = script[i].x, in.touch_y = script[i].y;
        }
        if (in.buttons || in.touching) {
            os::Lock lk(*input_lock);
            current_input = in;
            return;
        }
    }
    if (XInputGetState(0, &st) != ERROR_SUCCESS) {
        os::Lock lk(*input_lock);
        current_input = in;
        touch_mode = false;
        return;
    }
    const XINPUT_GAMEPAD &g = st.Gamepad;
    WORD b = g.wButtons, pressed = WORD(b & ~previous_buttons);
    previous_buttons = b;
    // Back + Start por 2 s: volta ao aplicativo padrao (Aurora/dashboard) com o log gravado, como a sonda
    static uint64_t exit_since = 0;
    if ((b & XINPUT_GAMEPAD_BACK) && (b & XINPUT_GAMEPAD_START)) {
        uint64_t now = os::now_ns();
        if (!exit_since) exit_since = now;
        if (now - exit_since > 2000000000ull) {
            LOG("frontend: Back + Start, saindo");
            log_flush();
            XLaunchNewImage(XLAUNCH_KEYWORD_DEFAULT_APP, 0);
        }
    } else {
        exit_since = 0;
    }
    bool lt = g.bLeftTrigger > 64;
    if (pressed & XINPUT_GAMEPAD_RIGHT_THUMB) {
        layout = (layout + 1) % LAYOUT_COUNT;
        LOG("frontend: layout %s", LAYOUT_NAMES[layout]);
    }
    show_bottom = (b & XINPUT_GAMEPAD_LEFT_THUMB) != 0;

    if (b & XINPUT_GAMEPAD_B) in.buttons |= BTN_B;
    if (b & XINPUT_GAMEPAD_X) in.buttons |= BTN_X;
    if (b & XINPUT_GAMEPAD_Y) in.buttons |= BTN_Y;
    if (b & XINPUT_GAMEPAD_LEFT_SHOULDER) in.buttons |= BTN_L;
    if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) in.buttons |= BTN_R;
    if (b & XINPUT_GAMEPAD_START) in.buttons |= BTN_START;
    if (b & XINPUT_GAMEPAD_BACK) in.buttons |= BTN_SELECT;
    if (b & XINPUT_GAMEPAD_DPAD_UP) in.buttons |= BTN_UP;
    if (b & XINPUT_GAMEPAD_DPAD_DOWN) in.buttons |= BTN_DOWN;
    if (b & XINPUT_GAMEPAD_DPAD_LEFT) in.buttons |= BTN_LEFT;
    if (b & XINPUT_GAMEPAD_DPAD_RIGHT) in.buttons |= BTN_RIGHT;
    in.circle_x = stick_to_circle(g.sThumbLX, g.sThumbLY, &in.circle_y);

    if (lt) {  // modo toque: o analogico direito move o cursor, A toca
        int16_t dy = 0, dx = stick_to_circle(g.sThumbRX, g.sThumbRY, &dy);
        cursor_x = clampv(cursor_x + float(dx) / 156.0f * 5.0f, 0.0f, float(BOTTOM_WIDTH - 1));
        cursor_y = clampv(cursor_y - float(dy) / 156.0f * 5.0f, 0.0f, float(SCREEN_HEIGHT - 1));
        if (b & XINPUT_GAMEPAD_A) {
            in.touching = true;
            in.touch_x = uint16_t(cursor_x);
            in.touch_y = uint16_t(cursor_y);
        }
    } else if (b & XINPUT_GAMEPAD_A) {
        in.buttons |= BTN_A;
    }
    os::Lock lk(*input_lock);
    current_input = in;
    touch_mode = lt;
}

// ---- imagem ----

void draw_cursor(std::vector<uint32_t> &px) {
    int cx = int(cursor_x), cy = int(cursor_y);
    for (int d = -6; d <= 6; d++) {
        int xs[2] = {cx + d, cx}, ys[2] = {cy, cy + d};
        for (int k = 0; k < 2; k++) {
            if (xs[k] < 0 || xs[k] >= BOTTOM_WIDTH || ys[k] < 0 || ys[k] >= SCREEN_HEIGHT) continue;
            uint32_t &p = px[size_t(ys[k]) * BOTTOM_WIDTH + xs[k]];
            p = (d == 0) ? 0xFFFF2020u : (p ^ 0x00FFFFFFu);
        }
    }
}

void upload(int screen) {
    static const int widths[2] = {TOP_WIDTH, BOTTOM_WIDTH};
    std::vector<uint32_t> &px = staging[screen];
    if (px.size() != size_t(widths[screen]) * SCREEN_HEIGHT) return;
    if (screen == 1 && touch_mode) draw_cursor(px);
    int next = 1 - current_buffer[screen];
    IDirect3DTexture9 *t = textures[screen][next];
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, NULL, 0))) return;
    for (int y = 0; y < SCREEN_HEIGHT; y++)
        memcpy((uint8_t *)lr.pBits + y * lr.Pitch, &px[size_t(y) * widths[screen]], widths[screen] * 4);
    t->UnlockRect(0);
    current_buffer[screen] = next;
    has_frame[screen] = true;
}

void rect(float x, float y, float w, float h, float r, float g, float b) {
    float x0 = x / 640.0f - 1.0f, x1 = (x + w) / 640.0f - 1.0f;
    float y0 = 1.0f - y / 360.0f, y1 = 1.0f - (y + h) / 360.0f;
    Vtx v[4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    float k[4] = {r, g, b, 1};
    dev->SetTexture(0, white);
    dev->SetPixelShaderConstantF(0, k, 1);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vtx));
}

void quad(int screen, float x, float y, float w, float h, float alpha, bool linear) {
    float x0 = x / 640.0f - 1.0f, x1 = (x + w) / 640.0f - 1.0f;
    float y0 = 1.0f - y / 360.0f, y1 = 1.0f - (y + h) / 360.0f;
    float k[4] = {1, 1, 1, alpha};
    if (src_now[screen].on) {
        // imagem da GPU girada como o LCD: coluna X da tela = linha row0 + X da imagem; linha Y = pixel 239 - Y
        uint32_t tw = 0, th = 0, tk = 1;
        IDirect3DTexture9 *t = (IDirect3DTexture9 *)pica::gpu::lcd_texture(src_now[screen].id, &tw, &th, &tk);
        if (!t) return;
        // Teste 17: com a resolucao interna, pixel por pixel (sem filtro) so quando a tela fica num multiplo inteiro
        // da textura (escala 2 no lado a lado, 3 no integrado); senao filtro linear
        float ratio = w / (float(src_now[screen].width) * float(tk));
        if (!(ratio >= 1.0f && fabsf(ratio - floorf(ratio + 0.5f)) < 0.01f)) linear = true;
        float u0 = 240.0f / float(tw), r0 = float(src_now[screen].row0) / float(th);
        float r1 = float(src_now[screen].row0 + src_now[screen].width) / float(th);
        Vtx v[4] = {{x0, y0, u0, r0}, {x1, y0, u0, r1}, {x0, y1, 0, r0}, {x1, y1, 0, r1}};
        dev->SetTexture(0, t);
        DWORD filter = linear ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, filter);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
        dev->SetPixelShaderConstantF(0, k, 1);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, alpha < 1.0f ? TRUE : FALSE);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vtx));
    } else {
        if (!has_frame[screen]) return;
        Vtx v[4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
        dev->SetTexture(0, textures[screen][current_buffer[screen]]);
        DWORD filter = linear ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, filter);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
        dev->SetPixelShaderConstantF(0, k, 1);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, alpha < 1.0f ? TRUE : FALSE);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vtx));
    }
    if (screen == 1) {
        bottom_rect[0] = x, bottom_rect[1] = y, bottom_rect[2] = w, bottom_rect[3] = h;
        if (touch_mode && src_now[1].on) {  // cruz do modo toque por cima da imagem da GPU
            float cx = x + cursor_x / float(BOTTOM_WIDTH) * w, cy = y + cursor_y / float(SCREEN_HEIGHT) * h;
            rect(cx - 9, cy - 1, 18, 3, 1.0f, 0.15f, 0.15f);
            rect(cx - 1, cy - 9, 3, 18, 1.0f, 0.15f, 0.15f);
        }
    }
}

void draw() {
    // o caminho de GPU troca o alvo: volta para o back buffer da tela
    dev->SetRenderTarget(0, backbuffer);
    dev->SetDepthStencilSurface(NULL);
    D3DVIEWPORT9 vp = {0, 0, 1280, 720, 0.0f, 1.0f};
    dev->SetViewport(&vp);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->Clear(0, NULL, D3DCLEAR_TARGET, fatal_flag ? D3DCOLOR_XRGB(160, 0, 0) : D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
    dev->SetVertexDeclaration(decl);
    dev->SetVertexShader(vshader);
    dev->SetPixelShader(pshader);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    if (show_bottom) {  // L3: tela de baixo cheia (320x240 * 3 = 960x720)
        quad(1, 160, 0, 960, 720, 1.0f, false);
        return;
    }
    switch (layout) {
    case LAYOUT_SIDE:
        quad(0, 0, 120, 800, 480, 1.0f, false);
        quad(1, 800, 180, 480, 360, 1.0f, true);
        break;
    case LAYOUT_INTEGRATED:
        quad(0, 40, 0, 1200, 720, 1.0f, false);
        quad(1, 1280 - 240 - 8, 720 - 180 - 8, 240, 180, touch_mode ? 1.0f : 0.7f, true);
        break;
    case LAYOUT_PIP:
        quad(0, 40, 0, 1200, 720, 1.0f, false);
        quad(1, 1280 - 320 - 8, 720 - 240 - 8, 320, 240, 1.0f, false);
        break;
    default:
        quad(0, 40, 0, 1200, 720, 1.0f, false);
        if (touch_mode) quad(1, 1280 - 480 - 8, 720 - 360 - 8, 480, 360, 1.0f, true);
    }
}

}  // namespace

void init() {
    frame_lock = new os::Mutex;
    input_lock = new os::Mutex;
    fatal_hook = on_fatal;
    init_video();
    init_audio();
    if (hle::settings().renderer) gpu_on = pica::gpu::init(dev);
    LOG("frontend: desenho %s", gpu_on ? "pela GPU (Xenos)" : "por software");
    load_script();
}

void run_loop() {
    // a thread dona do D3D: atende os lotes do PICA assim que chegam e apresenta logo depois do VBlank real (a espera
    // de VBlank do Present entao e imediata e nao segura os lotes)
    uint64_t since = os::now_ns(), present_ns = 0;
    uint32_t frames = 0;
    HANDLE events[2] = {vblank_event, gpu_on ? pica::gpu::work_event() : vblank_event};
    for (;;) {
        DWORD w = WaitForMultipleObjects(gpu_on ? 2 : 1, events, FALSE, 20);
        diag::set("D3D: atendendo a fila");
        if (gpu_on) pica::gpu::service();
        diag::set("D3D: apresentando");
        // apresenta no VBlank real; sem o aviso do VBlank (emulador), a cada ~33 ms
        static uint64_t last_present = 0;
        uint64_t t = os::now_ns();
        if (w == WAIT_OBJECT_0 || t - last_present >= 33000000ull) {
            last_present = t;
            poll_input();
            {
                os::Lock lk(*frame_lock);
                src_now[0] = gpu_src[0], src_now[1] = gpu_src[1];
            }
            for (int s = 0; s < 2; s++) {
                bool fresh = false;
                {
                    os::Lock lk(*frame_lock);
                    if (pending_new[s]) {
                        pending[s].swap(staging[s]);
                        pending_new[s] = false;
                        fresh = true;
                    }
                }
                if (fresh) upload(s);
            }
            uint64_t tp = os::now_ns();
            draw();
            dev->Present(NULL, NULL, NULL, NULL);
            present_ns += os::now_ns() - tp;
            if (gpu_on) pica::gpu::presented();
            ++frames;
        }
        // relatorio por tempo (a cada ~10 s), mesmo sem apresentacoes: zero apresentacoes = tela parada
        uint64_t now = os::now_ns();
        if (now - since >= 10000000000ull) {
            LOG("frontend: %u apresentacoes em %.1f s (desenho+Present %.1f ms cada); audio %llu blocos, %llu descartados",
                frames, (now - since) / 1e9, frames ? present_ns / 1e6 / frames : 0.0,
                (unsigned long long)audio_submitted, (unsigned long long)audio_dropped);
            present_ns = 0;
            since = now;
            frames = 0;
        }
    }
}

Input input() {
    os::Lock lk(*input_lock);
    return current_input;
}

void present(int screen, const uint32_t *argb, int width, int height) {
    if (screen < 0 || screen > 1 || height != SCREEN_HEIGHT) return;
    os::Lock lk(*frame_lock);
    pending[screen].assign(argb, argb + size_t(width) * height);
    pending_new[screen] = true;
    gpu_src[screen].on = false;
}

void present_gpu(int screen, uint32_t id, uint32_t row0, int width) {
    if (screen < 0 || screen > 1) return;
    os::Lock lk(*frame_lock);
    gpu_src[screen].on = true, gpu_src[screen].id = id, gpu_src[screen].row0 = row0, gpu_src[screen].width = width;
}

void vblank_done() {}

void play_audio(const int16_t *samples, int frames) {
    if (!source) return;
    while (frames > 0) {
        int16_t *chunk = chunks + chunk_next * CHUNK_FRAMES * 2;
        int n = std::min(frames, CHUNK_FRAMES - chunk_fill);
        memcpy(chunk + chunk_fill * 2, samples, n * 4);
        chunk_fill += n, samples += n * 2, frames -= n;
        if (chunk_fill < CHUNK_FRAMES) break;
        chunk_fill = 0;
        XAUDIO2_VOICE_STATE vs;
        source->GetState(&vs);
        if (vs.BuffersQueued >= UINT32(MAX_QUEUED)) {
            audio_dropped++;  // o jogo correu na frente do som: descarta um bloco em vez de acumular atraso
            continue;
        }
        XAUDIO2_BUFFER b;
        ZeroMemory(&b, sizeof(b));
        b.AudioBytes = CHUNK_FRAMES * 4;
        b.pAudioData = (const BYTE *)chunk;
        source->SubmitSourceBuffer(&b);
        audio_submitted++;
        chunk_next = (chunk_next + 1) % CHUNKS;
    }
}

}  // namespace frontend
#endif

