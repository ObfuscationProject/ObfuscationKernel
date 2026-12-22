/* C layout contract for the display/input/seat UAPI (version 1). Compiled
 * freestanding with -fsyntax-only for LP64 and ILP32 so the sizes hold on every
 * profile. */
#include "ok/uapi/display.h"
#include "ok/uapi/input.h"
#include <stddef.h>

_Static_assert(sizeof(struct ok_display_mode) == 32, "display mode");
_Static_assert(sizeof(struct ok_display_info) == 64 + OK_DISPLAY_MAX_MODES * 32, "display info");
_Static_assert(offsetof(struct ok_display_info, name) == 32, "display info name offset");
_Static_assert(offsetof(struct ok_display_info, modes) == 64, "display info modes offset");
_Static_assert(sizeof(struct ok_display_buffer_request) == 48, "buffer request");
_Static_assert(offsetof(struct ok_display_buffer_request, length) == 32, "buffer request length offset");
_Static_assert(sizeof(struct ok_display_present) == 24, "present");
_Static_assert(offsetof(struct ok_display_present, sequence) == 16, "present sequence offset");
_Static_assert(sizeof(struct ok_display_vblank) == 24, "vblank wait");
_Static_assert(offsetof(struct ok_display_vblank, sequence) == 8, "vblank sequence offset");
_Static_assert(sizeof(struct ok_display_event) == 32, "display event");
_Static_assert(sizeof(struct ok_input_event) == 16, "input event");
_Static_assert(offsetof(struct ok_input_event, value) == 12, "input event value offset");
_Static_assert(sizeof(struct ok_input_device_info) == 32 + OK_INPUT_DEVICE_NAME_CAPACITY, "input device info");
_Static_assert(sizeof(struct ok_input_axis_info) == 32, "input axis info");
_Static_assert(offsetof(struct ok_input_axis_info, minimum) == 8 &&
                   offsetof(struct ok_input_axis_info, resolution) == 16,
               "input axis info offsets");
_Static_assert(OK_INPUT_IOC_GET_AXIS != OK_INPUT_IOC_GET_INFO, "input requests");
_Static_assert(sizeof(struct ok_seat_lease) == 24, "seat lease");
_Static_assert(OK_DISPLAY_UAPI_VERSION == 2 && OK_INPUT_UAPI_VERSION == 1 && OK_SEAT_UAPI_VERSION == 1,
               "display version 2 (node major), version 1 records");
_Static_assert(OK_DISPLAY_NODE_MAJOR == 240U, "display node major");
