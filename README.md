# New Super Mario Bros. 2 — PS3 (port nativo)

Port nativo a **PlayStation 3** del runtime de *New Super Mario Bros. 2* recompilado
(3DS → C por Clockwork), compilado con el **SDK oficial de Sony 4.75** y el compilador
PPU de **SN Systems (`ps3ppusnc`)**, con **Visual Studio 2012 + ProDG** como IDE.
Basado en el proyecto [NewSuperMarioBros2-X360](https://github.com/Okxmir) (PC/Xbox 360);
misma filosofía: conservar el código recompilado del juego y cambiar solo la capa de plataforma.

![Mundo 1-2](screenshots/01-world-1-2-underground.jpg)

## Estado

- ✅ Runtime completo + código generado **compilan y enlazan con SNC 4.75**
- ✅ `EBOOT.BIN` SELF generado (`PS3\build_ps3.bat`) y proyecto VS2012 `SNC Release|PS3` verificado
- ✅ Paquete **PKG NPDRM** oficial (`PS3\package\NSMB2-PS3.pkg`, ver `PS3\package\LEEME.txt`)
- ⚠️ Render por **CPU (rasterizador PICA200 original)** presentado por RSX/libgcm;
  falta el backend PICA→RSX en GPU (es la optimización siguiente)
- ⚠️ Todavía **sin probar en hardware real**: el primer arranque en consola puede
  requerir ajustes (memoria LV2, scanout, rendimiento de la PPU monocore). El log
  `nsmb2.log` (`/dev_hdd0/tmp/nsmb2/`) es la herramienta de diagnóstico

## Requisitos

| Pieza | Detalle |
|---|---|
| Juego | Copia propia de *NSMB2 EUR rev.0* (CTR-P-ABEP) desencriptada `.3ds` |
| Recompilador | [Clockwork 3047d9e](https://github.com/watchmakerers/clockwork) (clonado en `Reference/`) |
| Python 3 | para `Tools\ctr_extract.py` / `prepare_recomp.py` (Rust vía `fetch_rust.py`) |
| SDK PS3 | Oficial SN Systems **4.75** (rutas típicas `C:\usr\local\cell` + `SN_PS3_PATH`) |
| IDE | Visual Studio 2012 Professional + ProDG/SceVSI (toolset **SNC**) |

> Este repo **no incluye** datos del juego (`GameData/`), ni el código generado
> (`Generated/`) ni el clon de Clockwork: se generan localmente desde tu propia copia.

## Build

```bat
:: 0) Verificar el SDK
PS3\check_sdk.bat

:: 1) Extraer el juego y generar el código recompilado
python -I Tools\ctr_extract.py "D:\Juegos\NSMB2.3ds" --verify-romfs
python -I Tools\prepare_recomp.py
Tools\recomp\recomp.exe emit GameData\NSMB2-EUR Generated\nsmb2-eur-pc

:: 2) Compilar para PS3 (SNC directo, sin VS abierto)
PS3\build_ps3.bat clean

:: 3) (Opcional) Empaquetar PKG NPDRM + carpeta PS3_GAME
python PS3\package\make_package_ps3.py
python PS3\package\fix_sfo_layout.py
```

**En Visual Studio 2012:** abrir `PS3\VS2012\NSMB2_PS3.sln`, configuración
**SNC Release | PS3**, F7. El proyecto usa `PlatformToolset=SNC`, enlaza con
`ps3ppuld` y copia el `.self` como `EBOOT.BIN` al paquete (PostBuildEvent).
La depuración en consola requiere ProDG/TMAPI.

**Probar en la PS3:** instalar `PS3\package\NSMB2-PS3.pkg` (XMB › Install Package,
CFW/DEX) o copiar `PS3\package\PS3_GAME\` a un USB para multiMAN/webMAN
(el `.cxi` pesa 339 MB: NTFS/exFAT o red, no FAT32).

## La capa PS3

| Componente | Xbox/PC | PS3 (este port) |
|---|---|---|
| OS / memoria | Win32 (`VirtualAlloc`, threads) | `sys_ppu_thread`, `sys_mutex/semaphore`, `cellFs`; ventana de 512 MiB LV2 (`sys_mmapper_*`, páginas 64 KiB bajo demanda) |
| Entrada | XInput | `cellPad` (DualShock 3): botones 3DS HID, stick + Cross = pantalla táctil |
| Audio | XAudio2 | `cellAudio` 2ch: resample DSP 32728 → 48000 Hz float, ring de 8 bloques |
| Video | D3D9/Xenos | PICA200 **por CPU** (sin tocar) + composición dual-screen 1280×720 y scanout RSX doble buffer |
| Archivos | Win32 | `cellFs` vía `os::` (`/app_home` = USRDIR del paquete) |

### Nota SNC/C++03

SNC 4.75 trae STL pre-C++11 (sin `shared_ptr`, `std::function`, `nullptr` ni lambdas,
y sin flags para activarlos). En vez de reescribir el kernel, `Source\runtime\core\base.h`
incluye —solo bajo `_PS3`— un shim mínimo (`shared_ptr`/`weak_ptr`/`function<void()>`
con conteo atómico, macros `nullptr`/`override`, `strnlen`/`getenv`), y los 8 lambdas
del runtime pasaron a functors equivalentes (válidos también en PC/Xbox).

## Estructura

```
Source/runtime/   Runtime compartido (core, kernel HLE, video PICA CPU, audio DSP)
PS3/Port/src/     Backend PS3: os_ps3 (vía core), frontend_ps3 (pad), audio_ps3, gpu_ps3 (RSX scanout)
PS3/VS2012/       Solución VS2012 (toolset SNC)
PS3/build_ps3.bat Build completo con SNC (compile → link → make_fself)
PS3/package/      Scripts de empaquetado PKG/PS3_GAME
Generated/        (local) código recompilado — ver Generated/README.txt
GameData/         (local) dump extraído — ver GameData/README.txt
Tools/            Extracción y preparación del recompilador
```

## Créditos y licencias

- Recompilador y runtime base: **Clockwork** (MIT, watchmakerers) — ver `licenses/`
- Proyecto original PC/Xbox: **NSMB2 Recompiled** (Okxmir, MIT) — ver `licenses/`
- Este port PS3 se distribuye bajo la misma licencia MIT del código incluido.
  El juego y todo su material son de Nintendo; este repo no contiene datos del juego.

## Documentación del port

- `PS3/README_PORT.md` — visión general, build y límites
- `PS3/PORT_STATUS_STAGE4.md` — estado verificado del build SNC/VS2012
- `PS3/package/LEEME.txt` — cómo instalar el paquete en la consola
