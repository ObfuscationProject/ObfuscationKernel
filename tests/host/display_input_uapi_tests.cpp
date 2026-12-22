// Layout contract for the display/input/seat UAPI (display version 2, input and seat version 1): fixed sizes on
// every profile, no padding surprises. Compiled with the host compiler for LP64
// and with -m32 where available for ILP32.
#include "ok/uapi/display.h"
#include "ok/uapi/input.h"

#include <cstddef>
#include <cstdio>

static_assert(sizeof(struct ok_display_mode) == 32);
static_assert(sizeof(struct ok_display_info) == 64 + OK_DISPLAY_MAX_MODES * 32);
static_assert(offsetof(struct ok_display_info, modes) == 64);
static_assert(sizeof(struct ok_display_buffer_request) == 48);
static_assert(offsetof(struct ok_display_buffer_request, length) == 32);
static_assert(sizeof(struct ok_display_present) == 24);
static_assert(sizeof(struct ok_display_vblank) == 24);
static_assert(sizeof(struct ok_display_event) == 32);
static_assert(sizeof(struct ok_input_event) == 16);
static_assert(offsetof(struct ok_input_event, value) == 12);
static_assert(sizeof(struct ok_input_device_info) == 32 + OK_INPUT_DEVICE_NAME_CAPACITY);
static_assert(sizeof(struct ok_input_axis_info) == 32 && offsetof(struct ok_input_axis_info, resolution) == 16);
static_assert(OK_INPUT_IOC_GET_AXIS != OK_INPUT_IOC_GET_INFO);
static_assert(sizeof(struct ok_seat_lease) == 24);
static_assert(OK_DISPLAY_UAPI_VERSION == 2 && OK_INPUT_UAPI_VERSION == 1 && OK_SEAT_UAPI_VERSION == 1,
              "display version 2 (node major), input and seat version 1");
static_assert(OK_DISPLAY_NODE_MAJOR == 240U, "/dev/displayN left the DRM major 226");
// Distinct request numbers per group.
static_assert(OK_DISPLAY_IOC_WAIT_VBLANK != OK_DISPLAY_IOC_PRESENT && OK_SEAT_IOC_ACQUIRE != OK_SEAT_IOC_RELEASE);

int main()
{
    std::puts("OK_HOST display_input_uapi layout=pass");
    return 0;
}
