#include "mouse_control.h"

bool scrolling_mode = false;

#define MOUSE_DIVISOR 1.0f
#define SCROLL_DIVISOR 12.0f

float mouse_accumulated_x = 0.0f;
float mouse_accumulated_y = 0.0f;

float scroll_accumulated_v = 0.0f;

static int32_t clamp_i32(int32_t val, int32_t min_val, int32_t max_val) {
    if (val < min_val) {
        return min_val;
    }
    if (val > max_val) {
        return max_val;
    }
    return val;
}

#ifdef POINTING_DEVICE_HIRES_SCROLL_ENABLE
static float get_scroll_resolution_multiplier(void) {
    return (float)pointing_device_get_hires_scroll_resolution();
}
#else
static float get_scroll_resolution_multiplier(void) {
    return 1.0f;
}
#endif

report_mouse_t pointing_device_task_user(report_mouse_t mouse_report) {
    mouse_accumulated_x += (float)mouse_report.x / MOUSE_DIVISOR;
    mouse_accumulated_y += (float)mouse_report.y / MOUSE_DIVISOR;

    int32_t move_x = (int32_t)mouse_accumulated_x;
    int32_t move_y = (int32_t)mouse_accumulated_y;
    mouse_accumulated_x -= (float)move_x;
    mouse_accumulated_y -= (float)move_y;

    mouse_report.x = (mouse_xy_report_t)clamp_i32(move_x, -MOUSE_REPORT_XY_MAX, MOUSE_REPORT_XY_MAX);
    mouse_report.y = (mouse_xy_report_t)clamp_i32(move_y, -MOUSE_REPORT_XY_MAX, MOUSE_REPORT_XY_MAX);

    if (scrolling_mode) {
        scroll_accumulated_v += ((float)move_y * get_scroll_resolution_multiplier()) / SCROLL_DIVISOR;
        int32_t scroll_v = (int32_t)scroll_accumulated_v;
        scroll_accumulated_v -= (float)scroll_v;
        mouse_report.v = (mouse_hv_report_t)clamp_i32(-scroll_v, -MOUSE_REPORT_HV_MAX, MOUSE_REPORT_HV_MAX);
        mouse_report.h = 0;
        mouse_report.x = 0;
        mouse_report.y = 0;
    }
    return mouse_report;
}

void set_scrolling_mode(bool enable) {
    scrolling_mode       = enable;
    scroll_accumulated_v = 0.0f;
}

bool get_scrolling_mode(void) {
    return scrolling_mode;
}
