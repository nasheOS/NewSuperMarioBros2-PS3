// First integration boundary. This file intentionally does not include main.cpp:
// main.cpp currently depends on Win32 exception handling, log writer and VirtualAlloc.
// Once core/base.h, core/log.cpp, core/mem.cpp and kernel primitives have PS3 variants,
// this entry point will call the shared loader/kernel/frontend sequence.
#include <stdio.h>
#include "frontend_ps3.h"
#include "gpu_ps3.h"
namespace ps3bridge {
int platform_probe() {
    if (!ps3frontend::init()) return -1;
    if (!ps3gpu::init(1280, 720)) { ps3frontend::shutdown(); return -2; }
    // Platform probe only: no generated NSMB2 code is linked in this stage.
    ps3gpu::shutdown(); ps3frontend::shutdown();
    return 0;
}
}
