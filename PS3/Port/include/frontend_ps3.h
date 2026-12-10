#pragma once
#include <stdint.h>
namespace ps3frontend {
struct Input {
    uint32_t buttons;
    int16_t circle_x, circle_y;
    bool touching;
    uint16_t touch_x, touch_y;
    Input() : buttons(0), circle_x(0), circle_y(0), touching(false), touch_x(0), touch_y(0) {}
};
bool init();
Input poll_input();
void shutdown();
}
