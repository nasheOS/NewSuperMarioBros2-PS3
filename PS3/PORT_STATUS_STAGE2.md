# PS3 port overlay — stage 2

Target: SN Systems / official PS3 SDK 4.75, VS2012 as IDE.

## Added source modules

- `Port/src/os_ps3.cpp`: native `cellFs` file and directory adapter, PS3 time/sleep.
- `Port/src/frontend_ps3.cpp`: DualShock 3 input mapping to the existing 3DS HID bit layout.
- `Port/src/audio_ps3.cpp`: `cellAudio` lifecycle; sample submission is intentionally disabled pending validation of the SDK 4.75 shared-port ring layout and conversion from 32728 Hz to 48 kHz.
- `Port/src/gpu_ps3.cpp`: libgcm initialization only. It is not yet a PICA200 renderer and does not present frames.
- `Port/src/runtime_bridge.cpp`: platform probe boundary, not the complete game entry point.

## Important integration blockers found in original sources

1. `core/base.h` unconditionally includes `windows.h` unless `_XBOX` is set. The PS3 target needs a platform-neutral base/compat layer.
2. `core/os.h` embeds Win32 `HANDLE` and `CRITICAL_SECTION`; `core/os.cpp` implements all those operations with Win32. `os_ps3.cpp` is a native adapter, but is not a drop-in replacement until `os.h` is split into a neutral interface.
3. `core/log.cpp`, `core/diag.cpp`, `core/mem.cpp`, `kernel/*.cpp`, and `main.cpp` also use Win32 APIs directly (events, critical sections, VirtualAlloc, SEH, interlocked ops, thread creation). They need separate PS3 implementations.
4. `frontend_xbox.cpp` must be excluded. `frontend_pc.cpp` is also excluded on PS3.
5. `video/gpu.cpp` is a D3D9/Xenos renderer with D3D9 surfaces, shaders, texture locks and Xbox resolve/tiling code. `gpu_ps3.cpp` currently only initializes libgcm. A full RSX backend must implement PICA surfaces, texture formats, shader translation, depth/stencil/blend state, transfers, LCD source/readback, and synchronization.
6. The archive does not contain `Generated/nsmb2-eur-pc`; the recompiled game C sources are therefore not available to link.

## Build status

This overlay is source work, not a verified PS3 build. The build host in this session does not have the proprietary SDK headers/compiler, so no claim is made that the files compile under SNC 4.75. Verify the CellAudio/CellFs declarations against the installed SDK headers before enabling these modules in the full target.

## Next integration sequence

1. Split `base.h`, `os.h`, `log`, and `diag` into platform-neutral interfaces plus Win32/Xbox/PS3 implementations.
2. Replace `VirtualAlloc` in `mem.cpp` with a PS3 reservation/commit strategy and verify the 3DS guest address window fits PPU address space.
3. Wire `frontend_ps3::poll_input()` to `frontend::Input`; finish the CellAudio ring and resampling path.
4. Implement RSX scanout/upload, then PICA-to-RSX draw state and shader translation.
5. Add a PS3 target build that links only shared runtime sources, PS3 backends, and generated game sources; package SELF/EBOOT only after a successful link.
