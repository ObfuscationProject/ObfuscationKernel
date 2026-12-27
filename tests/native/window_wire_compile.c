/* C clients use the same sizes on every profile. */
#include "ok/uapi/window.h"

#include <stddef.h>

#define WINDOW_RECORD(name, bytes)                                                                                     \
    _Static_assert(sizeof(struct ok_window_##name) == (bytes) && offsetof(struct ok_window_##name, size) == 0, #name)

WINDOW_RECORD(create, 48);
WINDOW_RECORD(event, 48);
WINDOW_RECORD(event_v2, 56);
WINDOW_RECORD(desktops, 296);
WINDOW_RECORD(retire_shell, 16);
_Static_assert(offsetof(struct ok_window_desktop_info, shell) == 24, "shell generation");
WINDOW_RECORD(input_method, 16);
WINDOW_RECORD(reposition, 24);
WINDOW_RECORD(output, 40);
WINDOW_RECORD(budget, 16);
WINDOW_RECORD(layer, 56);
WINDOW_RECORD(task, 16);
WINDOW_RECORD(toplevel, 536);
WINDOW_RECORD(text_field, 40);
WINDOW_RECORD(return_key, 24);

_Static_assert(OK_WINDOW_INPUT_METHOD_VERSION == 1, "field version");
_Static_assert(offsetof(struct ok_window_text_field, field) == 8, "generation");
_Static_assert(offsetof(struct ok_window_text_field, caret) == 24, "caret");
_Static_assert(offsetof(struct ok_window_return_key, field) == 8, "key generation");
_Static_assert(offsetof(struct ok_window_create, field) == 40, "candidate generation");
_Static_assert(offsetof(struct ok_window_event, flags) == 40, "v1 cancellation");
_Static_assert(offsetof(struct ok_window_event_v2, flags) == 40, "v2 cancellation");
_Static_assert(offsetof(struct ok_window_event_v2, field) == 48, "event generation");

_Static_assert(offsetof(struct ok_window_create, flags) == 32, "creation flags");
_Static_assert(offsetof(struct ok_window_desktop_info, activity_ns) == 16, "activity alignment");
_Static_assert(offsetof(struct ok_window_toplevel, application) == 24, "application");
_Static_assert(offsetof(struct ok_window_toplevel, title) == 280, "title");
_Static_assert(sizeof(struct ok_window_scene_window) == 336, "scene entry");

WINDOW_RECORD(pty_field, 40);
_Static_assert(OK_WINDOW_PTY_FIELD_VERSION == 1, "PTY field version");
_Static_assert(OK_WINDOW_IOC_BEGIN_PTY_FIELD == 0x6f57001fU, "PTY activation");
_Static_assert(offsetof(struct ok_window_pty_field, version) == 4, "PTY field version");
_Static_assert(offsetof(struct ok_window_pty_field, master_fd) == 12, "PTY master");
_Static_assert(offsetof(struct ok_window_pty_field, field) == 16, "PTY generation");
_Static_assert(offsetof(struct ok_window_pty_field, caret) == 24, "PTY caret");

WINDOW_RECORD(pty_text, 280);
_Static_assert(OK_WINDOW_IOC_WRITE_PTY_TEXT == 0x6f570020U, "PTY write");
_Static_assert(offsetof(struct ok_window_pty_text, version) == 4, "PTY text version");
_Static_assert(offsetof(struct ok_window_pty_text, master_fd) == 8, "PTY text master");
_Static_assert(offsetof(struct ok_window_pty_text, field) == 16, "PTY text generation");
_Static_assert(offsetof(struct ok_window_pty_text, text) == 24, "PTY text bytes");
