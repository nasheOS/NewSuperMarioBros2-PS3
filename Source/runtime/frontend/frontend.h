#pragma once
// Lado do host: o que o runtime pede ao frontend. Duas implementacoes: frontend_pc.cpp (verificacao no PC: grava
// quadros em BMP, entrada por roteiro) e frontend_xbox.cpp (Xbox 360: D3D9, XInput, XAudio2). Interface inspirada
// em runtime/src/frontend/frontend.h do Clockwork (MIT, (c) 2026 watchmakerers).
#include "../core/base.h"

namespace frontend {

const int TOP_WIDTH = 400, BOTTOM_WIDTH = 320, SCREEN_HEIGHT = 240;

// bits dos botoes do 3DS como o HID informa
const uint32_t BTN_A = 1u << 0, BTN_B = 1u << 1, BTN_SELECT = 1u << 2, BTN_START = 1u << 3, BTN_RIGHT = 1u << 4,
               BTN_LEFT = 1u << 5, BTN_UP = 1u << 6, BTN_DOWN = 1u << 7, BTN_R = 1u << 8, BTN_L = 1u << 9,
               BTN_X = 1u << 10, BTN_Y = 1u << 11, BTN_ZL = 1u << 14, BTN_ZR = 1u << 15;

struct Input {
    uint32_t buttons;
    int16_t circle_x, circle_y;  // cerca de +-156 com o direcional analogico todo inclinado
    bool touching;
    uint16_t touch_x, touch_y;  // pixels da tela de baixo
    Input() : buttons(0), circle_x(0), circle_y(0), touching(false), touch_x(0), touch_y(0) {}
};

// prepara janela/dispositivos; chamado uma vez antes do jogo
void init();
// laco do frontend na thread principal do host depois que o jogo comecou (Xbox: imagem e controles); nao volta
NORETURN void run_loop();

// entrada mais recente; qualquer thread
Input input();

// um quadro pronto de uma tela (0 de cima, 1 de baixo): ARGB de 32 bits na ordem do host, por linha,
// `width` x `height`. Chamado no VBlank (thread dos timers do kernel).
void present(int screen, const uint32_t *argb, int width, int height);
// a tela vem de uma imagem que ja esta na GPU (pica::gpu::lcd_texture(id)); coluna x da tela = linha row0 + x
void present_gpu(int screen, uint32_t id, uint32_t row0, int width);
// todas as telas daquele VBlank ja foram entregues
void vblank_done();

// enfileira `frames` amostras estereo s16 na taxa do DSP (32728 Hz); qualquer thread
void play_audio(const int16_t *samples, int frames);

}  // namespace frontend
