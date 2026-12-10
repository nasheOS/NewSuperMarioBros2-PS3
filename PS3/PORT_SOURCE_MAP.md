# Source integration map

| Existing runtime file | PS3 action | Current state |
|---|---|---|
| `Source/runtime/core/os.h` | Split interface from Win32 types; forward to `PS3/Port/src/os_ps3.cpp` | Not wired yet |
| `Source/runtime/core/os.cpp` | Exclude on PS3 | Native adapter exists separately |
| `Source/runtime/core/base.h` | Add `_PS3` platform branch; remove unconditional `windows.h` dependency | Not wired yet |
| `Source/runtime/frontend/frontend.h` | Keep public `Input` and callback API; adapt `ps3frontend::Input` | Mapping module exists; bridge pending |
| `Source/runtime/frontend/frontend_xbox.cpp` | Exclude on PS3 | Must not compile |
| `Source/runtime/frontend/frontend_pc.cpp` | Exclude on PS3 | Must not compile |
| `Source/runtime/video/gpu.h` | Preserve common PICA GPU API | Common API retained |
| `Source/runtime/video/gpu.cpp` | Exclude D3D9 implementation on PS3; implement all PICA GPU calls in RSX backend | Not implemented; GCM bootstrap only |
| `Source/runtime/main.cpp` | Replace Win32 SEH/entry/log startup with PS3 entry point, then call shared loader/kernel | Bridge placeholder exists |
| `Source/runtime/core/mem.cpp` | Replace `VirtualAlloc` with PS3 virtual-memory strategy | Not implemented |
| `Source/runtime/core/log.cpp`, `diag.cpp` | Replace Win32 critical sections, threads, file output and SEH | Not implemented |
| `Source/runtime/kernel/*.cpp` | Audit Win32 thread/event/interlocked calls and map to `sys_*` APIs | Not implemented |

## Required source selection for a future PS3 target

Do not compile `os.cpp`, either existing frontend, or `gpu.cpp` into the PS3 target. Compile their PS3 counterparts only after the neutral interfaces are split and every symbol in the shared headers is implemented. The present overlay is not yet a full runtime target.
