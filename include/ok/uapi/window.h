/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_WINDOW_H
#define OK_UAPI_WINDOW_H

/*
 * Window service UAPI (docs/modules/window-service.md): desktops,
 * windows and their buffers on /dev/windows. Native-endian, fixed-width
 * fields have the same layout on every profile. Initialize to zero and
 * set size to sizeof the record. A smaller size fails with EINVAL. A larger
 * one, through OK_WINDOW_MAX_RECORD, needs a zero tail, which replies leave
 * alone. So a program built with a later, longer record runs on this kernel
 * while it does not use the new fields, and a later kernel takes the sizes
 * declared here. Event and array strides are fixed for this interface.
 *
 * Each open of the node is one connection. It takes one role with
 * OK_WINDOW_IOC_CONNECT until close or revocation. Only the live opening
 * image can use a service role (requests, reads, poll and new mappings).
 * Ordinary program files can be passed. Private input stays with its opener.
 *
 *   manager  effective uid 0, one in the system: creates, ends and shows
 *            desktops. Desktops outlive it, for the next manager.
 *   compositor  the holder of the seat lease, one: says how large the screen
 *            and its frames are, reads the shown desktop's scene and composes its
 *            pictures. While it is connected, the seat's input goes to the shown
 *            desktop's windows and /dev/input delivers nothing. It may leave and
 *            another come: the windows stay.
 *   program  the uid of the desktop it names: owns windows on that desktop.
 *   shell  one manager-designated program per desktop with layer and task rights.
 *   input method  manager-designated process on an ordinary desktop.
 *
 * An unminimized window appears on its first PRESENT. The kernel allocates
 * its buffers; the program maps one with mmap(MAP_SHARED) at the returned
 * offset, draws, and presents it. Buffer and picture offsets are opaque,
 * page-aligned byte offsets that fit in 32 bits. Start each mapping exactly
 * at the returned offset. From presentation the buffer belongs to the
 * service until OK_WINDOW_EVENT_BUFFER_RELEASED names it. A mapping keeps the
 * descriptor's connection alive until unmap. Revocation still ends roles.
 *
 * read() returns whole events: with O_NONBLOCK EAGAIN when none is due,
 * otherwise it blocks. KEY, KEY_CONSUMED, REPEAT_STOP, BUTTON, candidate
 * WHEEL and FOCUS share an ordered queue of OK_WINDOW_MAX_QUEUED. A toplevel
 * CLOSE follows older input. State changes coalesce. For read() and GET_SCENE the
 * node checks the destinations first, then takes the events or scene once.
 * If a thread withdraws a destination during the copy, EFAULT can lose
 * only that connection's answer. A failed scene copy requests a new scene
 * without restoring damage. Only a complete, current answer lifts a cover.
 *
 * Serials skip zero. For CONFIGURE, an older nonzero serial is within
 * the preceding half of the uint32_t range. Match other tokens exactly.
 * Press serials are local to the desktop. A request that takes the
 * user's attention needs the serial of the newest one, which only the program
 * that received it may use. Switching desktops ends that permission.
 *
 * Errors: EPERM a role or uid the caller does not have; ENXIO no such desktop,
 * window or buffer, and any request of a connection that has ended; EBUSY a role
 * that is taken or a buffer in use; EINVAL a malformed record; ENOSPC a limit
 * below; EOVERFLOW a picture above the repaint limit; ENOMEM no memory;
 * EACCES a writable mapping of a picture by the compositor.
 */

#include <stdint.h>

/* CONNECT rejects any other version with EOPNOTSUPP. */
#define OK_WINDOW_UAPI_VERSION 3U

#define OK_WINDOW_MAX_RECORD 4096U
#define OK_WINDOW_MAX_DESKTOPS 9U      /* the greeter's included */
#define OK_WINDOW_MAX_CONNECTIONS 212U /* programs per desktop */
#define OK_WINDOW_MAX_WINDOWS 64U      /* per connection */
#define OK_WINDOW_MAX_DESKTOP_WINDOWS 256U
#define OK_WINDOW_MAX_BUFFERS 3U /* per window */
#define OK_WINDOW_MAX_DAMAGE 16U
#define OK_WINDOW_MAX_EDGE 8192U     /* pixels; a buffer is at most 256 MiB */
#define OK_WINDOW_MAX_QUEUED 256U    /* ordered events per connection */
#define OK_WINDOW_TEXT_CAPACITY 256U /* UTF-8 with its terminating zero */
#define OK_WINDOW_TYPE_CAPACITY 64U
#define OK_WINDOW_MAX_CLIPBOARD (1U << 20) /* bytes */

#define OK_WINDOW_ROLE_MANAGER 1U
#define OK_WINDOW_ROLE_PROGRAM 2U
#define OK_WINDOW_ROLE_COMPOSITOR 3U
#define OK_WINDOW_ROLE_SHELL 4U
#define OK_WINDOW_ROLE_INPUT_METHOD 5U

struct ok_window_connect
{
    uint32_t size;    /* sizeof(struct ok_window_connect) */
    uint32_t version; /* in: OK_WINDOW_UAPI_VERSION */
    uint32_t role;    /* OK_WINDOW_ROLE_* */
    uint32_t desktop; /* desktop roles: its number; others: 0 */
    uint32_t reserved[4];
};

/* One greeter slot and a share of picture storage are reserved. */
#define OK_WINDOW_DESKTOP_GREETER 1U

struct ok_window_desktop
{
    uint32_t size;    /* sizeof(struct ok_window_desktop) */
    uint32_t uid;     /* whose programs may connect */
    uint32_t flags;   /* OK_WINDOW_DESKTOP_* */
    uint32_t desktop; /* out: nonzero number, unique until reboot */
};

/* Manager: select a live unconnected open or reserve the child's next
 * open after exec. Zero pid clears the grant. Retire a live shell first. */
#define OK_WINDOW_DESIGNATE_NEXT_OPEN 1U

struct ok_window_designate
{
    uint32_t size;
    uint32_t desktop;
    uint32_t pid;
    uint32_t flags; /* OK_WINDOW_DESIGNATE_* */
};

/* GET_DESKTOPS subscribes the manager to DESKTOPS_CHANGED. */
#define OK_WINDOW_DESKTOP_SHOWN 2U
#define OK_WINDOW_DESKTOP_LOCKED 4U
#define OK_WINDOW_DESKTOP_LOCK_PENDING 8U
#define OK_WINDOW_DESKTOP_READY 16U
#define OK_WINDOW_DESKTOP_BLANKED 32U
#define OK_WINDOW_DESKTOP_SHELL_UNRESPONSIVE 64U
#define OK_WINDOW_DESKTOP_INPUT_METHOD 128U /* connected engine */

/* Manager: withdraw only the shell observed in GET_DESKTOPS. */
struct ok_window_retire_shell
{
    uint32_t size;
    uint32_t desktop;
    uint64_t shell;
};

struct ok_window_desktop_info
{
    uint32_t size;
    uint32_t desktop;
    uint32_t uid;
    uint32_t flags; /* OK_WINDOW_DESKTOP_* */
    uint32_t shell_pid;
    uint32_t reserved;
    uint64_t activity_ns; /* monotonic, 0 until input */
    uint64_t shell;       /* connection generation, zero when absent */
};

struct ok_window_desktops
{
    uint32_t size;
    uint32_t count;
    struct ok_window_desktop_info entries[OK_WINDOW_MAX_DESKTOPS];
};

#define OK_WINDOW_KIND_TOPLEVEL 1U
#define OK_WINDOW_KIND_POPUP 2U     /* above its parent, gone with it */
#define OK_WINDOW_KIND_LAYER 3U     /* shell only */
#define OK_WINDOW_KIND_CANDIDATE 4U /* input method, field names the activation */

#define OK_WINDOW_CREATE_UNDECORATED 1U /* toplevel with client-side decorations */
#define OK_WINDOW_CREATE_GRABBED 2U     /* popup: serial of opening press required */
#define OK_WINDOW_CREATE_PASSIVE 4U     /* popup: no outside-press dismissal */

struct ok_window_reposition
{
    uint32_t size;
    uint32_t window;
    int32_t x, y;
    uint32_t width, height;
    uint32_t token; /* nonzero, EBUSY until CONFIGURE returns it */
};

/* CREATE_WINDOW takes a positive extent except for a layer, which takes
 * zero until SET_LAYER. Only a popup takes parent and x,y. Its flags
 * are zero, GRABBED or PASSIVE. Only a toplevel accepts UNDECORATED.
 * A candidate needs the live field. Leave all unused inputs zero. */
struct ok_window_create
{
    uint32_t size;   /* sizeof(struct ok_window_create) */
    uint32_t kind;   /* OK_WINDOW_KIND_* */
    uint32_t parent; /* popup: a window of this connection; toplevel: 0 */
    uint32_t width;  /* wanted, at most OK_WINDOW_MAX_EDGE */
    uint32_t height;
    int32_t x; /* popup: relative to the parent; toplevel: must be 0 */
    int32_t y;
    uint32_t window; /* out: its number, never 0 */
    uint32_t flags;  /* OK_WINDOW_CREATE_* */
    uint32_t serial; /* GRABBED: press, else zero */
    uint64_t field;  /* candidate only */
};

#define OK_WINDOW_SET_TITLE 1U
#define OK_WINDOW_SET_APPLICATION 2U
#define OK_WINDOW_SET_LIMITS 4U /* toplevel only */
#define OK_WINDOW_SET_STATE 8U
#define OK_WINDOW_SET_CURSOR 16U

#define OK_WINDOW_STATE_MINIMIZED 1U
#define OK_WINDOW_STATE_MAXIMIZED 2U

/* What the pointer looks like. The kernel names the shape, the compositor has the
 * pictures: a window's own over its content, a resize shape over an edge. */
#define OK_WINDOW_CURSOR_ARROW 0U
#define OK_WINDOW_CURSOR_TEXT 1U
#define OK_WINDOW_CURSOR_HAND 2U
#define OK_WINDOW_CURSOR_WAIT 3U
#define OK_WINDOW_CURSOR_CROSS 4U
#define OK_WINDOW_CURSOR_MOVE 5U
#define OK_WINDOW_CURSOR_HORIZONTAL 6U   /* the left or right edge */
#define OK_WINDOW_CURSOR_VERTICAL 7U     /* the top or bottom edge */
#define OK_WINDOW_CURSOR_DIAGONAL 8U     /* the top left or bottom right corner */
#define OK_WINDOW_CURSOR_ANTIDIAGONAL 9U /* the others */
#define OK_WINDOW_CURSOR_HIDDEN 10U

struct ok_window_set
{
    uint32_t size; /* sizeof(struct ok_window_set) */
    uint32_t window;
    uint32_t fields;        /* OK_WINDOW_SET_*: what to take from this record */
    uint32_t state;         /* OK_WINDOW_STATE_* */
    uint32_t minimum_width; /* 0: no limit */
    uint32_t minimum_height;
    uint32_t maximum_width;
    uint32_t maximum_height;
    uint32_t cursor; /* OK_WINDOW_CURSOR_* */
    uint32_t reserved[3];
    char title[OK_WINDOW_TEXT_CAPACITY];
    char application[OK_WINDOW_TEXT_CAPACITY];
};

#define OK_WINDOW_FORMAT_XRGB8888 1U
#define OK_WINDOW_FORMAT_ARGB8888 2U /* premultiplied */

/* GET_BUDGET: four-byte pixels per picture, before edge and slot limits.
 * A snapshot, no reservation. CREATE_BUFFER returns EOVERFLOW
 * above max_pixels for ordinary pictures. ENOSPC reports competing charges or occupied slots. */
struct ok_window_budget
{
    uint32_t size;
    uint32_t max_pixels;       /* permanent ceiling for two equal pictures */
    uint32_t available_pixels; /* one more picture now */
    uint32_t pair_pixels;      /* each of two more equal pictures now */
    uint32_t service_pixels;   /* one more OK_WINDOW_BUFFER_SERVICE picture now */
};

/* For layers and candidates: memory that ordinary programs cannot use up. At
 * most two pictures, together one output for a shell and a quarter for an
 * engine, less where memory is short. GET_BUDGET has what is left. Pictures of
 * an earlier service count until nothing maps them. */
#define OK_WINDOW_BUFFER_SERVICE 1U

struct ok_window_buffer
{
    uint32_t size; /* sizeof(struct ok_window_buffer) */
    uint32_t window;
    uint32_t width;
    uint32_t height;
    uint32_t format; /* OK_WINDOW_FORMAT_* */
    uint32_t flags;  /* OK_WINDOW_BUFFER_* */
    uint32_t buffer; /* out: its number in this connection, never 0 */
    uint32_t pitch;  /* out: bytes per row */
    uint64_t length; /* out: mmap length in bytes, whole pages */
    uint64_t offset; /* out: mmap offset on this descriptor */
};

struct ok_window_rectangle
{
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

/* Oversized popup or candidate with an older or zero serial:
 * EAGAIN, keep the buffer and repaint for the newest CONFIGURE. */
struct ok_window_present
{
    uint32_t size; /* sizeof(struct ok_window_present) */
    uint32_t window;
    uint32_t buffer;
    uint32_t serial;       /* the newest CONFIGURE this picture answers, or 0 */
    uint32_t damage_count; /* 0: all of it; else at most OK_WINDOW_MAX_DAMAGE */
    uint32_t reserved[3];
    struct ok_window_rectangle damage[OK_WINDOW_MAX_DAMAGE]; /* inside the buffer */
};

/* CONFIGURE gives width and height in values[0..1]. The last two are
 * resolved x,y for popups (parent-relative) and candidates (screen),
 * OK_WINDOW_STATE_* and zero otherwise. */
#define OK_WINDOW_EVENT_CONFIGURE 1U
#define OK_WINDOW_EVENT_CLOSE 2U           /* overlay outside press: its serial, otherwise zero */
#define OK_WINDOW_EVENT_BUFFER_RELEASED 3U /* values[0]: the buffer */
#define OK_WINDOW_EVENT_DISMISSED 4U       /* popup or candidate withdrawn for good, destroy it */
#define OK_WINDOW_EVENT_DESKTOP_ENDED 5U   /* window 0; every later request is ENXIO */
#define OK_WINDOW_EVENT_FOCUS 6U           /* values[0]: 1 keys come to this window, 0 no longer */
#define OK_WINDOW_EVENT_KEY 7U             /* values: evdev code, 1 pressed or 0 released */
#define OK_WINDOW_EVENT_BUTTON 8U          /* values: evdev code, 1 or 0, x, y in the window */
#define OK_WINDOW_EVENT_POINTER 9U         /* values: x, y, 1 inside or 0 left */
#define OK_WINDOW_EVENT_WHEEL 10U          /* values: steps up, steps right, x, y */
/* Queue overflow cancels grabs and press serials. No key or button is
 * down again until a fresh press. Window names the focus, or 0. */
#define OK_WINDOW_EVENT_SYNC_LOST 11U
/* Window 0; to the program with the focus: an item it has neither SET nor GOT yet. */
#define OK_WINDOW_EVENT_CLIPBOARD 12U

/* Draw the next picture. A scene with this window's picture was shown
 * or its turn passed. FRAME does not prove the picture was visible.
 * A scene replaced with black leaves the request for a later scene.
 * DISMISSED or destruction cancels the wait without a final FRAME. */
#define OK_WINDOW_EVENT_FRAME 13U
#define OK_WINDOW_EVENT_SCENE 14U  /* compositor, window 0: GET_SCENE has something new */
#define OK_WINDOW_EVENT_LOCKED 15U /* manager, window 0; values: the desktop, 1 when the kernel blanked the screen */

#define OK_WINDOW_EVENT_DESKTOPS_CHANGED 16U /* query again, coalesced */
#define OK_WINDOW_EVENT_OUTPUT_CHANGED 17U

#define OK_WINDOW_EVENT_LIST_CHANGED 18U /* shell: enumerate again */

/* TEXT_FIELD: window, field, caret x/y/width/height. All zero on reset. */
#define OK_WINDOW_EVENT_TEXT_FIELD 19U
/* Program: ordered decision, no key to dispatch. A forwarded KEY has
 * values[2] = KEY_FORWARD. A recovered KEY has values[2] = 0. */
#define OK_WINDOW_EVENT_KEY_CONSUMED 20U
/* Program: stop repeating this serial now. Its ordered KEY release still follows. */
#define OK_WINDOW_EVENT_REPEAT_STOP 21U
#define OK_WINDOW_FIELD_BEGIN 1U
#define OK_WINDOW_FIELD_UPDATE 2U
#define OK_WINDOW_FIELD_END 3U
#define OK_WINDOW_FIELD_CHECK 4U

struct ok_window_text_field
{
    uint32_t size;
    uint32_t window;
    uint64_t field; /* BEGIN: zero in, fresh generation out. Others: exact generation. */
    uint32_t action;
    uint32_t peer_pid;                /* CHECK only, from SO_PEERCRED */
    struct ok_window_rectangle caret; /* BEGIN and UPDATE only, content coordinates */
};

/* BEGIN with a guarded recipient. Use SET_TEXT_FIELD for CHECK, UPDATE and END.
 * ENXIO while the terminal hides a line (ICANON without ECHO), the way of
 * getpass and login to read a password. Every change of ICANON, ECHO, the
 * foreground group or the session ends the field. A password read without
 * ICANON, or on a remote host, is not recognized. */
struct ok_window_pty_field
{
    uint32_t size;
    uint32_t reserved;
    uint32_t window;
    int32_t master_fd; /* writable PTY master of the opening process */
    uint64_t field;    /* zero in, fresh recipient generation out */
    struct ok_window_rectangle caret;
};

/* Literal conversion without control characters, one enqueue. Retry EAGAIN
 * with the same field. */
#define OK_WINDOW_MAX_PTY_TEXT 256U

struct ok_window_pty_text
{
    uint32_t size;
    uint32_t reserved;
    int32_t master_fd;
    uint32_t length; /* 1..OK_WINDOW_MAX_PTY_TEXT, no terminator */
    uint64_t field;  /* exact generation returned by BEGIN_PTY_FIELD */
    uint8_t text[OK_WINDOW_MAX_PTY_TEXT];
};

#define OK_WINDOW_KEY_FORWARD 1U
#define OK_WINDOW_KEY_CONSUME 2U
#define OK_WINDOW_KEY_DISPATCHED 3U /* program: handled decision, same widget */
#define OK_WINDOW_MAX_INTERCEPTED 64U

struct ok_window_return_key
{
    uint32_t size;
    uint32_t serial;
    uint64_t field;
    uint32_t action;
    uint32_t reserved;
};

/* In `flags` of a KEY or BUTTON release: the user did not let go. The device that
 * held it was unplugged, the compositor went away, or the desktop was hidden
 * while the button was down. A withdrawn popup can also cancel its grab.
 * End the press in order and undo what it began without clicking. */
#define OK_WINDOW_RELEASE_CANCELLED 1U

#define OK_WINDOW_MODIFIER_SHIFT 1U
#define OK_WINDOW_MODIFIER_CONTROL 2U
#define OK_WINDOW_MODIFIER_ALT 4U
#define OK_WINDOW_MODIFIER_SUPER 8U
#define OK_WINDOW_MODIFIER_CAPS_LOCK 16U
#define OK_WINDOW_MODIFIER_NUM_LOCK 32U
#define OK_WINDOW_MODIFIER_ALT_GR 64U /* the right Alt key */

struct ok_window_event
{
    uint32_t size; /* sizeof(struct ok_window_event) */
    uint32_t type; /* OK_WINDOW_EVENT_* */
    uint32_t window;
    uint32_t serial; /* configure revision, press identity or zero */
    int32_t values[4];
    uint32_t modifiers;    /* OK_WINDOW_MODIFIER_* at the event, after a KEY */
    uint32_t milliseconds; /* input or frame time modulo 2^32 */
    uint32_t flags;        /* OK_WINDOW_RELEASE_*, otherwise 0 */
    uint32_t token;        /* CONFIGURE after REPOSITION, otherwise zero */
    uint64_t field;        /* TEXT_FIELD, engine keys, decisions and recovered offers */
};

/* The compositor's: the screen and what it draws around a toplevel. */
struct ok_window_screen
{
    uint32_t size; /* sizeof(struct ok_window_screen) */
    uint32_t width;
    uint32_t height;
    uint32_t title;  /* height of the title bar */
    uint32_t button; /* cell width, whole cells from right: close, maximize, minimize */
    uint32_t border; /* around the title bar and the window */
    uint32_t grip;   /* how far outside the window the pointer still resizes, >= border */
    uint32_t reserved;
};

#define OK_WINDOW_ACTION_ACTIVATE 1U /* on top, with the focus */
#define OK_WINDOW_ACTION_MOVE 2U     /* the window follows the pointer until the release */
#define OK_WINDOW_ACTION_RESIZE 3U   /* its edges do */

#define OK_WINDOW_EDGE_LEFT 1U
#define OK_WINDOW_EDGE_RIGHT 2U
#define OK_WINDOW_EDGE_TOP 4U
#define OK_WINDOW_EDGE_BOTTOM 8U

/* Shell. Start at cursor 0, repeat with the returned cursor. Window 0 ends the list. */
struct ok_window_toplevel
{
    uint32_t size;
    uint32_t cursor;
    uint32_t window;
    uint32_t pid;   /* opening PID */
    uint32_t state; /* OK_WINDOW_STATE_* */
    uint32_t flags; /* OK_WINDOW_SCENE_* */
    char application[OK_WINDOW_TEXT_CAPACITY];
    char title[OK_WINDOW_TEXT_CAPACITY];
};

#define OK_WINDOW_TASK_ACTIVATE 1U
#define OK_WINDOW_TASK_MINIMIZE 2U
#define OK_WINDOW_TASK_CLOSE 3U

struct ok_window_task
{
    uint32_t size;
    uint32_t window;
    uint32_t action; /* OK_WINDOW_TASK_* */
    uint32_t reserved;
};

/* Eight shell windows and one candidate are outside ordinary admission. */
#define OK_WINDOW_MAX_LAYERS 8U
#define OK_WINDOW_MAX_PROGRAM_WINDOWS (OK_WINDOW_MAX_DESKTOP_WINDOWS - OK_WINDOW_MAX_LAYERS - 1U)
#define OK_WINDOW_LAYER_BACKGROUND 1U
#define OK_WINDOW_LAYER_PANEL 2U
#define OK_WINDOW_LAYER_OVERLAY 3U
#define OK_WINDOW_LAYER_LOCK 4U /* greeter desktop only */

#define OK_WINDOW_KEYBOARD_NONE 0U
#define OK_WINDOW_KEYBOARD_ON_DEMAND 1U
#define OK_WINDOW_KEYBOARD_EXCLUSIVE 2U

struct ok_window_layer
{
    uint32_t size;
    uint32_t window;
    uint32_t layer;
    uint32_t anchors; /* OK_WINDOW_EDGE_* */
    uint32_t width;   /* zero stretches between opposite anchors */
    uint32_t height;
    uint32_t left, right, top, bottom; /* margins */
    uint32_t exclusive;                /* depth from a single anchored edge, including margin */
    uint32_t keyboard;
    uint32_t output, scale; /* reserved, zero */
};

/* GET_OUTPUT subscribes to OUTPUT_CHANGED. Zero extent until SET_SCREEN. */
struct ok_window_output
{
    uint32_t size;
    uint32_t output;
    uint32_t scale;
    uint32_t width;
    uint32_t height;
    struct ok_window_rectangle work;
    uint32_t reserved;
};

struct ok_window_action
{
    uint32_t size; /* sizeof(struct ok_window_action) */
    uint32_t window;
    uint32_t action; /* OK_WINDOW_ACTION_* */
    uint32_t serial; /* of the newest press, received by this connection */
    uint32_t edges;  /* RESIZE: OK_WINDOW_EDGE_*, not opposite ones */
    uint32_t reserved[3];
};

/* The desktop's one clipboard item. SET copies it and needs the newest press, as
 * an action does; it outlives the program. GET is for the program whose window has
 * the focus (EPERM otherwise) and copies as much as there is room for: ask with
 * length 0, make room, and pass the answered record again. Another item may have
 * come between, so compare `item` and length.
 * SET leaves the old item on copy failure. A competing update can cause EBUSY. */
struct ok_window_clipboard
{
    uint32_t size;   /* sizeof(struct ok_window_clipboard) */
    uint32_t serial; /* SET: of the newest press; GET: 0 */
    uint32_t length; /* SET: bytes, 0 clears it; GET: the room, out: the item's bytes */
    uint32_t item;   /* SET: 0; GET: ignored; out: the item's number, 0 when there never was one */
    uint64_t data;   /* the address of the bytes, 0 with length 0 */
    uint32_t reserved[2];
    char type[OK_WINDOW_TYPE_CAPACITY]; /* a media type: printable ASCII with a zero,
                                         * spaces only after the first ';'; GET: out */
};

/* One window of the scene that has a picture and is not hidden. */
#define OK_WINDOW_SCENE_FOCUSED 1U
#define OK_WINDOW_SCENE_UNDECORATED 2U /* omit the server frame */
#define OK_WINDOW_SCENE_UNRESPONSIVE 4U

struct ok_window_scene_window
{
    uint32_t size;
    uint32_t window;
    uint32_t kind;  /* OK_WINDOW_KIND_*: only decorated toplevels have frames */
    uint32_t state; /* OK_WINDOW_STATE_* */
    uint32_t flags; /* OK_WINDOW_SCENE_* */
    int32_t x;      /* of the picture on the screen; the frame is outside it */
    int32_t y;
    uint32_t width; /* of the picture */
    uint32_t height;
    uint32_t format; /* OK_WINDOW_FORMAT_* */
    uint32_t pitch;
    uint32_t picture; /* its number, not used for another as long as it is mapped */
    uint32_t title;   /* another number whenever the title changed */
    uint32_t reserved;
    uint64_t length; /* to map it, read only, at `offset` of this descriptor */
    uint64_t offset;
    uint32_t damage_count; /* what changed in the picture since the scene before; 0: nothing */
    uint32_t padding;
    struct ok_window_rectangle damage[OK_WINDOW_MAX_DAMAGE];
};

/* The compositor's view of the shown desktop, bottom to top. The pictures of a
 * scene stay in compositor ownership until FRAME_DONE or the next GET_SCENE.
 * Existing mappings survive destruction. A first mapping can already fail.
 * Present with ok_display_present.scene set to the returned serial.
 * Both array and header must pass the initial write checks.
 * A later copy fault loses the answer.
 * On lease loss existing read-only picture mappings, including forked
 * copies, read as zero. Scene and frame requests then return ENXIO. */
struct ok_window_scene
{
    uint32_t size;     /* sizeof(struct ok_window_scene) */
    uint32_t capacity; /* the room at `windows`; ENOSPC and nothing taken when it is too small */
    uint64_t windows;  /* the address of struct ok_window_scene_window[capacity] */
    uint32_t serial;   /* out: the scene's */
    uint32_t desktop;  /* out: 0 when none is shown */
    uint32_t count;    /* out */
    uint32_t cursor;   /* out: OK_WINDOW_CURSOR_* */
    int32_t pointer_x; /* out */
    int32_t pointer_y;
    uint32_t reserved[2];
};

/* Report the newest scene when shown or when its turn passed. */
struct ok_window_frame
{
    uint32_t size;         /* sizeof(struct ok_window_frame) */
    uint32_t serial;       /* of the scene */
    uint32_t milliseconds; /* completion time on the clock of the display events */
    uint32_t reserved;
};

/* The compositor's: the title of a window of the shown desktop. */
struct ok_window_title
{
    uint32_t size; /* sizeof(struct ok_window_title) */
    uint32_t window;
    uint32_t serial; /* out: as `title` of the scene */
    uint32_t reserved;
    char title[OK_WINDOW_TEXT_CAPACITY]; /* out */
};

/* END_DESKTOP, SHOW_DESKTOP (0 for none), LOCK, UNLOCK, DESTROY_WINDOW
 * and DESTROY_BUFFER take a number by value. Other requests take a
 * pointer to the corresponding record. */
#define OK_WINDOW_IOC_CONNECT 0x6f570001U
#define OK_WINDOW_IOC_CREATE_DESKTOP 0x6f570002U
#define OK_WINDOW_IOC_END_DESKTOP 0x6f570003U
#define OK_WINDOW_IOC_SHOW_DESKTOP 0x6f570004U
#define OK_WINDOW_IOC_CREATE_WINDOW 0x6f570005U
#define OK_WINDOW_IOC_DESTROY_WINDOW 0x6f570006U
#define OK_WINDOW_IOC_SET_WINDOW 0x6f570007U
#define OK_WINDOW_IOC_CREATE_BUFFER 0x6f570008U
#define OK_WINDOW_IOC_DESTROY_BUFFER 0x6f570009U
#define OK_WINDOW_IOC_PRESENT 0x6f57000aU
#define OK_WINDOW_IOC_ACT 0x6f57000bU
#define OK_WINDOW_IOC_SET_SCREEN 0x6f57000cU
/* Manager. LOCK hides the desktop at once and shows the greeter's (ENXIO without
 * one); it cannot be shown again before UNLOCK, which does not show it. The LOCKED
 * event follows once its last picture has left every display. One second
 * after the first pending LOCK, or on compositor loss, the kernel requests
 * black and retries failed flushes. A blank requests a fresh scene.
 * END_DESKTOP returns EBUSY while the lock awaits a frame or blank. */
#define OK_WINDOW_IOC_LOCK 0x6f57000dU
#define OK_WINDOW_IOC_UNLOCK 0x6f57000eU
#define OK_WINDOW_IOC_SET_CLIPBOARD 0x6f57000fU
#define OK_WINDOW_IOC_GET_CLIPBOARD 0x6f570010U
#define OK_WINDOW_IOC_GET_SCENE 0x6f570011U
#define OK_WINDOW_IOC_FRAME_DONE 0x6f570012U
#define OK_WINDOW_IOC_GET_TITLE 0x6f570013U
#define OK_WINDOW_IOC_GET_DESKTOPS 0x6f570014U
#define OK_WINDOW_IOC_GET_OUTPUT 0x6f570015U
#define OK_WINDOW_IOC_SET_LAYER 0x6f570016U
#define OK_WINDOW_IOC_GET_TOPLEVEL 0x6f570017U
#define OK_WINDOW_IOC_TASK 0x6f570018U
#define OK_WINDOW_IOC_REPOSITION 0x6f570019U
#define OK_WINDOW_IOC_SET_TEXT_FIELD 0x6f57001aU
#define OK_WINDOW_IOC_RETURN_KEY 0x6f57001bU
#define OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD 0x6f57001cU
#define OK_WINDOW_IOC_RETIRE_SHELL 0x6f57001dU
#define OK_WINDOW_IOC_GET_BUDGET 0x6f57001eU
#define OK_WINDOW_IOC_BEGIN_PTY_FIELD 0x6f57001fU
#define OK_WINDOW_IOC_WRITE_PTY_TEXT 0x6f570020U
#define OK_WINDOW_IOC_DESIGNATE_SHELL 0x6f570021U

#endif
