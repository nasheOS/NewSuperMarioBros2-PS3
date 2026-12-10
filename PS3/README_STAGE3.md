# Stage 3 — PS3 PPU runtime overlay

Target: SN Systems / official PS3 SDK 4.75, SDK root `C:\usr\local\cell`.

## What changed

1. `Source/runtime/core/base.h`, `os.h`, `mem.cpp`, `mem.h`, and `include/recomp.h` now have a `_PS3` path. The memory manager reserves the 512 MiB guest address window with LV2 mmapper and commits 64 KiB pages on demand, rather than attempting a 512 MiB `VirtualAlloc`.
2. `Source/runtime/core/os_ps3.cpp` supplies the shared `os::` interface using PPU mutexes/semaphores/threads and CellFs.
3. `Source/runtime/main.cpp` now has a PS3 entry point and follows the same common runtime sequence: dump -> guest memory -> loader -> kernel -> frontend.
4. Win32 wall-clock/tick dependencies in the kernel and filesystem service were replaced in the PS3 branch.
5. PS3 logger, diagnostics and worker-pool variants were added.
6. The original CPU PICA rasterizer is retained. `gpu_stub_ps3.cpp` prevents the D3D9/Xenos `gpu.cpp` from being compiled.
7. `gpu_ps3.cpp` now creates two mapped RSX scanout buffers and flips a composed ARGB frame. It does not yet translate PICA texture/TEV/shader state into RSX draw calls.
8. A 32728 -> 48000 Hz linear stereo resampling primitive was added. The CellAudio shared-port ring writer is not enabled yet.

## Important build limitations

- This environment does not contain Sony's proprietary SDK 4.75 headers/compiler, so this overlay has **not** been compiled with SNC. Check declarations against the local SDK headers and report the first compiler error before treating it as build-ready.
- The ZIP does not contain `Generated/nsmb2-eur-pc`. The common `main.cpp` and `loader.cpp` are connected, but the game cannot link until the recompiler output is generated locally. The repository README documents the `Tools/recomp/recomp.exe emit ...` step. Do not distribute generated game code or assets.
- `PS3/PS3_RUNTIME_SOURCES.txt` is the source-selection checklist. The existing VS2012 project still builds the PPU probe only; VS2012 is acting as the IDE, while SNC performs PPU compilation.
- The RSX path currently presents CPU-rendered frames. PICA texture upload, shader/TEV translation, depth/stencil/blend state and hardware draw submission remain separate work.
- CellAudio resampling is present, but audio is not audible until the SDK 4.75 `CellAudioPortConfig` shared ring is wired and tested.

## Files that must not be compiled together

Compile PS3 variants instead of Win32 variants:

- `core/os_ps3.cpp` instead of `core/os.cpp`
- `core/log_ps3.cpp` instead of `core/log.cpp`
- `core/diag_ps3.cpp` instead of `core/diag.cpp`
- `core/pool_ps3.cpp` instead of `core/pool.cpp`
- `frontend_ps3_runtime.cpp` instead of `frontend_pc.cpp` / `frontend_xbox.cpp`
- `gpu_stub_ps3.cpp` instead of `video/gpu.cpp`

`PS3/Port/src/os_ps3.cpp` from the earlier overlay is retained only as a historical `ps3os` adapter and should not be compiled with the new `core/os_ps3.cpp`.
