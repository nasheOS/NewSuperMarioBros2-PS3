// DualShock 3 input adapter. Button mapping preserves the runtime's 3DS HID bits.
// Right stick + Cross emulates the 3DS touch pointer; no pressure/touch panel is present on DS3.
#include "frontend_ps3.h"
#include <cell/pad.h>
#include <cell/sysmodule.h>
#include <math.h>

namespace ps3frontend {
namespace {
bool g_pad_ready = false;
int16_t axis_to_circle(uint8_t v) {
    int x = (int)v - 128; const int dead = 18;
    if (x > -dead && x < dead) return 0;
    if (x > 0) x -= dead; else x += dead;
    int out = x * 156 / 110; if (out > 156) out = 156; if (out < -156) out = -156;
    return (int16_t)out;
}
}
bool init() {
    cellSysmoduleLoadModule(CELL_SYSMODULE_IO);  // como los samples oficiales de pad (475)
    if (cellPadInit(CELL_PAD_MAX_PORT_NUM) != CELL_OK) return false;
    g_pad_ready = true;
    return true;
}
Input poll_input() {
    Input out; if (!g_pad_ready) return out;
    CellPadData d; if (cellPadGetData(0, &d) != CELL_PAD_OK || d.len == 0) return out;
    const uint16_t d1 = d.button[CELL_PAD_BTN_OFFSET_DIGITAL1];
    const uint16_t d2 = d.button[CELL_PAD_BTN_OFFSET_DIGITAL2];
    if (d2 & CELL_PAD_CTRL_CROSS)    out.buttons |= (1u << 0);  // 3DS A
    if (d2 & CELL_PAD_CTRL_CIRCLE)   out.buttons |= (1u << 1);  // 3DS B
    if (d1 & CELL_PAD_CTRL_SELECT)   out.buttons |= (1u << 2);
    if (d1 & CELL_PAD_CTRL_START)   out.buttons |= (1u << 3);
    if (d1 & CELL_PAD_CTRL_RIGHT)   out.buttons |= (1u << 4);
    if (d1 & CELL_PAD_CTRL_LEFT)    out.buttons |= (1u << 5);
    if (d1 & CELL_PAD_CTRL_UP)      out.buttons |= (1u << 6);
    if (d1 & CELL_PAD_CTRL_DOWN)    out.buttons |= (1u << 7);
    if (d2 & CELL_PAD_CTRL_R1)      out.buttons |= (1u << 8);
    if (d2 & CELL_PAD_CTRL_L1)      out.buttons |= (1u << 9);
    if (d2 & CELL_PAD_CTRL_TRIANGLE)out.buttons |= (1u << 10);
    if (d2 & CELL_PAD_CTRL_SQUARE)  out.buttons |= (1u << 11);
    if (d2 & CELL_PAD_CTRL_L2)      out.buttons |= (1u << 14);
    if (d2 & CELL_PAD_CTRL_R2)      out.buttons |= (1u << 15);
    out.circle_x = axis_to_circle(d.button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]);
    out.circle_y = (int16_t)-axis_to_circle(d.button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]);
    if (d2 & CELL_PAD_CTRL_CROSS) {
        const int rx = d.button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X];
        const int ry = d.button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y];
        out.touching = true;
        out.touch_x = (uint16_t)((rx * 319) / 255);
        out.touch_y = (uint16_t)((ry * 239) / 255);
    }
    return out;
}
void shutdown() { if (g_pad_ready) cellPadEnd(); g_pad_ready = false; }
}
