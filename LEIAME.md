# NewSuperMarioBros2-X360

*[English](README.md) | Português*

Port nativo e não oficial de **New Super Mario Bros. 2** (Nintendo 3DS) para Xbox 360, **em desenvolvimento**.

Não é um emulador de 3DS. O jogo é traduzido a partir da sua própria cópia para um `.xex` nativo, que roda direto no Xbox 360, com os gráficos, o som e o controle do próprio console. As duas telas do 3DS aparecem lado a lado na TV. Versão-base: a europeia.

**Estado:** já dá para jogar bem num Xbox 360 de verdade. Nos meus testes joguei de um jogo novo até a fase 1-4 (as fases, o mapa, a torre e o chefe dela) e a Caça às Moedas com os pacotes da DLC. Roda perto de 60 fps na maior parte do tempo, com uma pequena agarradinha de vez em quando. Ainda estou testando o resto do jogo e caprichando nos detalhes.

**Nenhum dado do jogo é ou será incluído:** nada de ROM, arquivos do jogo, DLC, chaves ou recursos da Nintendo. É preciso ter a sua própria cópia do jogo. Nunca compartilhe os arquivos gerados pelo build: eles contêm código traduzido do jogo. Por favor, não me peça ROMs.

## Capturas (Xbox 360 de verdade)

| | |
|---|---|
| ![Mundo 1-2](screenshots/01-world-1-2-underground.jpg) | ![Mapa do Mundo 1](screenshots/02-world-1-map.jpg) |
| ![Mundo 1-3](screenshots/03-world-1-3.jpg) | ![Torre do Mundo 1](screenshots/04-world-1-tower.jpg) |
| ![Chefe da torre](screenshots/05-tower-boss.jpg) | ![Mundo 1-4](screenshots/06-world-1-4.jpg) |

## Como compilar

**Requisitos:**
- Windows com o Visual Studio 2010 e o SDK do Xbox 360 (XDK) instalados (variável de ambiente `XEDK` definida).
- Visual Studio 2022 Build Tools com a parte de C++ (o recompilador é linkado com ele).
- Python 3.
- O dump do seu próprio cartucho europeu (`CTR-P-ABEP`, revisão 0), descriptografado, em `.3ds`.
- O código do recompilador [Clockwork](https://github.com/watchmakerers/clockwork), commit `3047d9e`, em `Reference/clockwork-3047d9e`:
  `git clone https://github.com/watchmakerers/clockwork Reference/clockwork-3047d9e`
  `git -C Reference/clockwork-3047d9e checkout 3047d9e`
- Opcional, para a DLC da Caça às Moedas: o `.cia` da DLC do seu próprio 3DS e as chaves do seu console (`aes_keys.txt`, formato do Citra) em `3DS-AES-Keys/`.

**Passos** (na pasta do repositório):
1. Extraia o seu cartucho: `python -I Tools\ctr_extract.py "<seu dump>.3ds" --verify-romfs`
2. Baixe o Rust e compile o recompilador: `python -I Tools\fetch_rust.py` e depois `python -I Tools\prepare_recomp.py`
3. Traduza o jogo: `Tools\recomp\recomp.exe emit GameData\NSMB2-EUR Generated\nsmb2-eur-pc`
4. Prepare o código para o compilador do Xbox 360: `python -I Tools\xenon_postpass.py`
5. Gere os arquivos de sistema que o jogo pede (dados de Mii e fonte, a partir de substitutos livres): `powershell -ExecutionPolicy Bypass -File Tools\prepare_system.ps1`
6. Opcional, DLC: `python -I Tools\dlc_decrypt.py "<sua DLC>.cia"`
7. Compile: `powershell -ExecutionPolicy Bypass -File Xbox360\build_xex.ps1 -Gen`
8. Monte a pasta do console: `powershell -ExecutionPolicy Bypass -File Xbox360\package_console.ps1`

O resultado é a pasta `Builds\stage\NSMB2X360`. Copie para o console (por exemplo `Hdd1:\Games\NSMB2X360`) e abra o `default.xex` pela sua dashboard (Aurora, FSD...). Os saves ficam na pasta `save` ao lado dele. Na primeira vez o jogo prepara os shaders na pasta `shadercache` e pode agarrar um pouco até terminar.

O `PC\build_pc.ps1` compila uma versão de PC do mesmo runtime. Eu uso só para testes.

## Controles

- A, B, X, Y são os mesmos do 3DS. LB/RB = L/R. Analógico esquerdo = Circle Pad. D-pad. Start. Back = Select.
- Segure LT para o modo de toque (o cursor anda com o analógico direito e o A toca). O R3 troca o layout das telas. Segure L3 para ver a tela de baixo cheia.
- Back + Start por 2 segundos sai do jogo.

## Achou um bug ou glitch? Me avise

Se algo der errado (imagem, som, travamento, lentidão...), abra uma [issue](../../issues/new/choose). Ajuda muito mandar o arquivo **`nsmb2.log`** que o jogo grava ao lado do `default.xex`, o que você estava fazendo e, se puder, um vídeo curto ou uma foto.

## Créditos

- [Clockwork](https://github.com/watchmakerers/clockwork), do watchmakerers (MIT): o recompilador e o runtime em que este port se baseia (licença em `licenses/`)
- [New Super Mario Bros. 2 Recompiled](https://github.com/Okxmir/new-super-mario-bros-2-recompiled), do Okxmir (MIT): o port de PC, de onde adaptei para o console as correções do jogo e os passos de preparação (licença em `licenses/`)
- [citra_system_archives](https://github.com/B3n30/citra_system_archives), do B3n30 (GPL-2.0): gera substitutos livres dos arquivos de sistema do 3DS que o jogo precisa (dados de Mii e a fonte compartilhada, feita com as fontes Montserrat e GNU Unifont). O `prepare_system.ps1` baixa e roda no seu PC; nada dele vem incluído aqui
- Usados como referência: [nsmb2-headers](https://github.com/SMBNext/nsmb2-headers), do SMBNext, [nsmb2-linux-recompiled](https://github.com/HassanB48/nsmb2-linux-recompiled), do HassanB48, e [Luigi's Mansion 2 Recompiled](https://github.com/Okxmir/luigis-mansion-2-recompiled), do Okxmir
- Formatos de arquivo pela documentação pública do [3dbrew](https://www.3dbrew.org)
- Testado pelo caminho com o [Xenia](https://github.com/xenia-canary/xenia-canary) e o Citra

New Super Mario Bros. 2, Mario e Nintendo 3DS são marcas da Nintendo. Projeto de fã, sem vínculo com a Nintendo e sem o apoio dela.
