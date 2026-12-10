// PS3 bring-up backend: deliberately selects the original CPU PICA rasterizer.
// This avoids compiling the D3D9/Xenos implementation. Hardware PICA shader translation is a later stage.
#include "gpu.h"
namespace pica { namespace gpu {
bool init(void *device) { (void)device; return false; }
void *work_event() { return 0; }
bool service() { return false; }
void presented() {}
void report(double seconds) { (void)seconds; }
bool active() { return false; }
void begin_draw() {}
void triangle(const Vertex &, const Vertex &, const Vertex &) {}
void mesh_vertex(const Vertex &v, MeshVertex &m) { (void)v; memset(&m, 0, sizeof(m)); }
void add_mesh(const MeshVertex *, const Vertex *, uint32_t, const uint32_t *, uint32_t) {}
uint32_t gpu_program(const FlatProgram *, const VsLayout &) { return 0; }
float *add_shaded(uint32_t, uint32_t, uint32_t, const uint32_t *, uint32_t, const Vec4 *) { return 0; }
bool skipping() { return true; }
float *raw_base() { return 0; }
void end_draw() {}
void flush() {}
void memory_filled(uint32_t, uint32_t, uint32_t, uint32_t) {}
void before_cpu_read(uint32_t, uint32_t) {}
bool display_transfer(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
bool lcd_source(uint32_t, uint32_t, uint32_t *, uint32_t *) { return false; }
void *lcd_texture(uint32_t, uint32_t *, uint32_t *, uint32_t *) { return 0; }
void read_lcd(uint32_t, uint32_t, int, uint32_t *out) { (void)out; }
} }
