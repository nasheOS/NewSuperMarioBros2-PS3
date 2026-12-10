#pragma once
// HLE do firmware de audio do DSP do 3DS: a cada quadro de audio (160 amostras a ~32,7 kHz) le a configuracao das
// vozes e do mixer que o jogo gravou na RAM do DSP, toca os buffers de amostras das 24 vozes, mistura, devolve o
// estado das vozes e manda o estereo final para a saida de audio do host. Portado de runtime/src/audio/dsp_hle.h
// do Clockwork (MIT, (c) 2026 watchmakerers).
#include "../core/base.h"

namespace audio {

const int SAMPLES_PER_FRAME = 160;
const int SAMPLE_RATE = 32728;

// limpa vozes e mixer (o jogo (re)inicializou o DSP)
void reset();
// produz um quadro de audio (as tres fases abaixo em seguida)
void tick();
// o quadro em fases: tick_in le a configuracao que o jogo gravou na RAM do DSP e tick_out grava o estado das vozes e
// as amostras finais; as duas so com a trava do kernel (o jogo parado). tick_mix toca e mistura, sem a trava.
void tick_in();
void tick_mix();
void tick_out();
// amostras decodificadas desde o ultimo relatorio (o relatorio zera)
extern uint64_t decoded_samples;

}  // namespace audio
