# NSMB2 para PlayStation 3 — SN Systems SDK 4.75 + Visual Studio 2012

Port nativo del runtime de NSMB2 (recompilado) a PS3 con el SDK oficial de Sony,
compilador PPU de SN Systems (`ps3ppusnc`) y VS2012/ProDG como IDE.

## Instalación verificada en esta máquina

- SDK: `C:\usr\local\cell` (version-SDK 475.001) — `ps3ppusnc 470.1.12878.0`
- ProDG: `C:\Program Files (x86)\SN Systems\PS3` (`SN_PS3_PATH`), SceVSI en VS2012
- VS2012: `C:\Program Files (x86)\Microsoft Visual Studio 11.0`
- Juego: `GameData\NSMB2-EUR\NSMB2-EUR.cxi` (dump propio EUR) · código en `Generated\nsmb2-eur-pc\` (72 `.c`)

Comprobar: `PS3\check_sdk.bat`

## Cómo compilar

### Opción A — script (recomendado, sin VS abierto)

```bat
PS3\build_ps3.bat          rem compila lo que falte y genera build\EBOOT.BIN
PS3\build_ps3.bat clean    rem borra build\obj y recompila todo (~10-15 min por el codigo generado)
PS3\build_ps3.bat probe    rem smoke test minimo (port_probe)
```

Usa directamente `ps3ppusnc` / `ps3ppuld` / `make_fself` del SDK. No necesita nmake ni MSBuild.

### Opción B — Visual Studio 2012 (toolset SNC oficial)

Abrir `PS3\VS2012\NSMB2_PS3.sln`, configuración **SNC Release | PS3** (o SNC Debug), F7.
El proyecto usa `PlatformToolset=SNC` de SceVSI/ProDG (mismo formato que los samples
del SDK, p. ej. `samples\sdk\graphics\gcm\basic`), compila con `ps3ppusnc`, enlaza con
`ps3ppuld`, genera el `.self` y copia `build\package\USRDIR\EBOOT.BIN` (PostBuildEvent).
La depuración en consola requiere ProDG/TMAPI como en cualquier proyecto PS3 SNC.

> Nota: `CELL_SDK` en esta máquina vale `/C/usr/local/cell` (formato MSYS). Los scripts
> del port usan `C:\usr\local\cell` fijo y VS usa `$(SCE_PS3_ROOT)` (= `C:/usr/local/cell`).

## Paquete para probar en una PS3 (CFW / homebrew)

```
PS3\build\package\USRDIR\EBOOT.BIN      <- generado
PS3\build\package\USRDIR\NSMB2-EUR.cxi  <- copiar desde GameData\NSMB2-EUR\
```

El runtime busca el juego en `/app_home` (USRDIR) y, si no está, en
`/dev_hdd0/tmp/nsmb2`. Log y partidas: `nsmb2.log` y carpetas `save\` bajo el
directorio de datos escribible.

## Qué se portó (stage 4)

| Pieza | Xbox/PC | PS3 |
|---|---|---|
| OS/memoria | Win32 threads/files/`VirtualAlloc` | `sys_ppu_thread`, `sys_mutex/semaphore`, `cellFs`, ventana 512 MiB LV2 `sys_mmapper_*` con páginas 64 KiB bajo demanda (`core/os_ps3.cpp`, `core/mem.cpp`) |
| Entrada | XInput | `cellPad` (DualShock 3), mapeo 3DS HID, stick+Cross = touch (`Port/src/frontend_ps3.cpp`) |
| Audio | XAudio2 | `cellAudio` puerto 2ch: resample 32728→48000 Hz float y ring de 8 bloques (`Port/src/audio_ps3.cpp`) |
| Video | D3D9/Xenos GPU | **Rasterizador CPU PICA200 original** (`video/gpu_stub_ps3.cpp` desactiva la GPU D3D9; `pica/raster/shader/transfer` intactos) + composición dual-screen 1280×720 y scanout RSX/libgcm doble buffer (`Port/src/gpu_ps3.cpp`, `frontend_ps3_runtime.cpp`) |
| FS juego | archivos Win32 | `cellFs` vía `os::` (data_dir → `/app_home`) |

### Compatibilidad SNC/C++03 (solo `_PS3`, no toca PC/Xbox)

SNC 4.75 trae STL pre-C++11: sin `shared_ptr`, `std::function`, `nullptr`, lambdas ni
`override`. Sin reescribir el kernel se añadió un shim mínimo en `core/base.h`
(`#define nullptr NULL`, `#define override`, `strnlen`/`getenv`, y
`std::shared_ptr`/`weak_ptr`/`enable_shared_from_this`/`make_shared`/`std::function<void()>`
con conteo atómico). Los 8 lambdas del runtime se reemplazaron por functors
equivalentes en `kernel.cpp`, `svc.cpp`, `hle/gsp.cpp` y `hle/system.cpp`
(válidos también en PC/Xbox).

## Estado y límites honestos

- **Compila y enlaza** con SNC 4.75 (runtime + 72 archivos generados) y genera
  `EBOOT.BIN` SELF válido. Ver `PORT_STATUS_STAGE4.md`.
- **No probado en hardware real todavía**: es el primer arranque en consola el que
  confirmará timings, memoria LV2 (reserva de 512 MiB) y el scanout RSX.
- El render es por **CPU (PICA software)** presentado por RSX; no hay backend
  PICA→RSX de shaders/texturas (TEV) en GPU. Es el camino de bring-up correcto:
  conserva el comportamiento PICA200 y permite ver el juego antes de optimizar.
- `gpu_ps3.cpp` fuerza 720p (buffer 1280×720). Pool de shading PICA = 1 vía (PPU monocore).

## Fuentes del target PS3

`PS3\ps3_sources.txt` (36 `.cpp` del runtime+port) + `Port\src\ps3_process_param.c`
(`SYS_PROCESS_PARAM`) + `Generated\nsmb2-eur-pc\*.c` (72, C99). Excluidos a propósito:
`core/os.cpp`, `core/log.cpp`, `core/diag.cpp`, `core/pool.cpp`,
`frontend_pc.cpp`, `frontend_xbox.cpp`, `video/gpu.cpp` (D3D9).
