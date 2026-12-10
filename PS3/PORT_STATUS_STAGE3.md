# Stage 3 — PPU core integration and CPU-PICA bring-up

Target: SN Systems SNC / official PS3 SDK 4.75, root `C:\usr\local\cell`.

## Implemented in this overlay

- `core/base.h`: `_PS3` path no longer includes `windows.h`; PPU big-endian helpers added for little-endian guest memory and `NORETURN`/atomic compatibility.
- `core/os.h` + `core/os_ps3.cpp`: PS3-native mutexes, semaphores, PPU threads, CellFs file/directory operations, time and sleep. Compile `os_ps3.cpp` instead of `os.cpp`.
- `core/mem.cpp`: reserves the 512 MiB guest address window with LV2 mmapper and commits 64 KiB pages on demand. This preserves the runtime's contiguous `recomp_mem + guest_address` model while backing only committed pages.
- `include/recomp.h`: PS3 PPU endian-aware guest loads/stores.
- `main.cpp`: PS3 entry path uses the same `open_game_dump -> mem::init -> load_game -> kernel::init/start -> frontend::run_loop` sequence without Win32 SEH.
- `kernel.cpp`, `hle/fs.cpp`, `hle/system.cpp`: removed the direct Win32 wall-clock/tick calls in the PS3 path.
- `log_ps3.cpp`, `diag_ps3.cpp`, `pool_ps3.cpp`: PS3 variants for logger, diagnostics and worker pool. Compile instead of Win32 implementations.
- `gpu_stub_ps3.cpp`: deliberately selects the existing CPU PICA rasterizer; it is not a hardware PICA shader backend.
- `PS3/Port/src/gpu_ps3.cpp`: two-buffer RSX scanout path for the composed ARGB frame.
- `frontend_ps3_runtime.cpp`: adapts the runtime frontend interface, composes two screens, polls the DS3 adapter and forwards 32728 Hz audio packets.
- `audio_resampler_ps3.cpp`: linear 32728 -> 48000 Hz stereo conversion primitive (not yet connected to the CellAudio ring).

## Not completed / cannot be claimed yet

1. The `CellAudio` ring-buffer sink is still disabled. The conversion primitive exists, but `CellAudioPortConfig` fields and shared-buffer ownership must be checked against the installed SDK 4.75 headers before submitting audio.
2. `gpu_ps3.cpp` now allocates two main-memory display buffers, registers them with GCM and flips the CPU-produced framebuffer. This is RSX scanout only: PICA texture uploads, TEV/combiner translation, vertex/fragment shader translation, depth/blend state and GPU-side draw submission are not implemented yet.
3. The original D3D9/Xenos `video/gpu.cpp` must not be compiled on PS3. The new stub keeps software PICA rendering active for bring-up. Hardware RSX rendering requires a separate PICA register/state translator and shader compiler path.
4. The archive still has no `Generated/` directory or generated recompilation C/C++ translation units. `recomp_lookup`, `recomp_functions`, and the game entry points therefore cannot be linked into a playable title.
5. Kernel/service sources still contain platform assumptions outside the files patched here; the first full SNC build will reveal remaining compile errors.

## Required source selection for a PS3 runtime target

Use `core/os_ps3.cpp`, `core/log_ps3.cpp`, `core/diag_ps3.cpp`, `core/pool_ps3.cpp`, `video/gpu_stub_ps3.cpp`, `frontend_ps3_runtime.cpp`, the CellPad adapter, and the PS3 audio/GCM modules. Exclude `core/os.cpp`, `core/log.cpp`, `core/diag.cpp`, `core/pool.cpp`, `frontend_pc.cpp`, `frontend_xbox.cpp`, and `video/gpu.cpp`.

This is source integration work, not a verified SNC build. The SDK is proprietary and is not installed in this build container, so no successful compile or EBOOT is claimed.
