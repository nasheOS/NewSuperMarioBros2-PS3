# Stage 4 — Build PS3 completo con SNC 4.75 (verificado en esta máquina)

Fecha: 2026-12-10 · SDK: `C:\usr\local\cell` (475.001) · Compilador: `ps3ppusnc 470.1.12878.0`

## Resultado

- **Runtime completo + código generado compilan y enlazan**:
  36 `.cpp` del runtime/port + `ps3_process_param.c` + 72 `.c` de `Generated\nsmb2-eur-pc`.
- **EBOOT.BIN generado**: `PS3\build\EBOOT.BIN` (49.898.188 bytes, SELF SCE válido vía `make_fself`).
- **Paquete listo**: `PS3\build\package\USRDIR\` = `EBOOT.BIN` + `NSMB2-EUR.cxi`.
- Rebuild incremental (`PS3\build_ps3.bat` sin clean) limpia y reenlaza al tocar fuentes.
- El probe mínimo también genera SELF (102 KB) con `build_ps3.bat probe`.
- **Visual Studio 2012 verificado**: `PS3\VS2012\NSMB2_PS3.sln` configuración
  `SNC Release|PS3` (PlatformToolset SNC de SceVSI/ProDG) compila las 109 fuentes,
  enlaza y genera `NSMB2_PS3.self` (49.739.900 bytes) + copia a `build\package\USRDIR\EBOOT.BIN`
  por PostBuildEvent. Detalle: el toolset pasa `-Xc-=rtti` por defecto; el proyecto lo
  re-activa con `-Xc+=rtti` en AdditionalOptions (el kernel usa `dynamic_cast`).

## Cómo se llegó (errores reales de SNC y su fix)

1. Headers de rutas inexistentes en 475 → `sys/memory.h` (hay `sys_mmapper_*`, no `sys/mmapper.h`),
   directorios CellFs en `cell/fs/cell_fs_file_api.h`, video-out en `sysutil/sysutil_sysparam.h`
   (`resolutionId`, sin campo `stereo`), `sys_time_get_system_time` en `sys/sys_time.h`.
2. Detalles de API 475: `mutex_attr.attr_protocol/attr_recursive`, `cellFsOpen(..., const void* arg, size)`,
   `SYS_MEMORY_ACCESS_RIGHT_ANY`, GCM en `cell::Gcm` (`using namespace cell::Gcm`).
3. **SNC es C++03 con STL vieja** (sin flags `--std=c++11` posibles: configuración EDG cerrada):
   - `nullptr`/`override` → macros en `base.h` (solo `_PS3`, verificado que SNC los trata como identificadores).
   - `INT32_MAX` → `__STDC_LIMIT_MACROS` + fallback en `recomp.h`.
   - `strnlen`, `getenv` → shims (LV2 no tiene entorno).
   - `std::shared_ptr/weak_ptr/enable_shared_from_this/make_shared/std::function<void()>` → shim
     C++03 en `base.h` con conteo atómico `__sync_*` y bind de `enable_shared_from_this` por deducción.
   - 8 lambdas → functors equivalentes (`kernel.cpp`, `svc.cpp`, `hle/gsp.cpp`, `hle/system.cpp`).
4. `LightingState` movido a `video/internal.h` (con `Vec3/Light/LutUse`): con SNC, `delete` de tipo
   incompleto en `raster.cpp` no llamaba al destructor (warning 416 eliminado).
5. `os::make_dir/remove_dir` nuevos en la capa `os` (Win32 + `cellFs`); `fs.cpp` ya no usa
   `CreateDirectoryA/RemoveDirectoryA` directos. `THREAD_PRIORITY_ABOVE_NORMAL` guardado en PS3.
   Pool PICA = 1 vía en PS3 (PPU monocore); `SYSTEM_INFO` solo en PC.
6. Arranque: `cellSysmoduleLoadModule(FS/IO)` en `main()` PS3, `IO` antes de `cellPadInit`,
   audio carga `CELL_SYSMODULE_AUDIO`. GCM fuerza 720p para el buffer 1280×720 y espera flip
   antes de reutilizar el buffer trasero.

## Audio (cerrado en esta etapa)

`Port/src/audio_ps3.cpp`: puerto `cellAudio` 2ch/8 bloques, ring float en `portAddr`,
resampler lineal 32728→48000 (`audio_resampler_ps3.cpp`), bloques de 256 frames,
nunca escribe el bloque en reproducción (`readIndexAddr`), descarta si el write lo alcanza.

## Video (sin cambios de fondo, honestos)

Se conserva el **PICA200 por CPU original** (stubs de GPU D3D9 en `gpu_stub_ps3.cpp`);
RSX/libgcm solo presenta el frame compuesto 1280×720 (doble buffer en memoria principal).
No hay traducción PICA→RSX de shaders/TEV/texturas todavía: es la etapa siguiente si se
quiere rendimiento de GPU; el comportamiento visual del juego es el del Clockwork.

## Pendiente solo en hardware

No ejecutado en una PS3 real en esta sesión. Al primer arranque a vigilar:
reserva LV2 de 512 MiB (`sys_mmapper_allocate_address` en `mem::init`), scanout RSX,
y cuellos de botella del raster CPU en PPU (pool 1 vía). El `.cxi` va en USRDIR
(`/app_home`); si se lanza suelto, copiarlo junto al EBOOT o a `/dev_hdd0/tmp/nsmb2/`.
En PS3 retail el SELF necesita firma oficial; en CFW/debug los homebrew loaders lo aceptan.

## Clockwork / Generated (resuelto)

El error original (`tools\recomp\src` no encontrado) era porque faltaba el clon.
Ahora `Reference\clockwork-3047d9e\tools\recomp\src` existe, `Tools\recomp\recomp.exe`
está compilado y `Generated\nsmb2-eur-pc` tiene 73 archivos usados por este build.
