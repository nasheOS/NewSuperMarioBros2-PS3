#pragma once
#include <stdint.h>
namespace ps3gpu {
bool init(uint32_t width, uint32_t height);
// Initializes RSX scanout and two display buffers. This is a framebuffer presenter,
// not yet a PICA-to-RSX draw/texture/shader translator.
// Presents one CPU-composed XRGB/ARGB framebuffer through the RSX display buffers.
bool present_argb(const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t pitch_bytes);
void shutdown();
bool ready();
uint32_t width();
uint32_t height();
}
