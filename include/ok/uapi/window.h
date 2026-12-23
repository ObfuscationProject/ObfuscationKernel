#ifndef OK_UAPI_WINDOW_H
#define OK_UAPI_WINDOW_H

/*
 * Window service UAPI, version 1 (docs/modules/window-service.md): desktops,
 * windows and their buffers on /dev/windows. Fixed-width records with a size
 * prefix; no pointers, no C++ types, the same layout on every profile.
 *
 * Each open of the node is one connection. It takes one role with
 * OK_WINDOW_IOC_CONNECT and keeps it until it is closed:
 *
 *   manager  effective uid 0, one in the system: creates, ends and shows
 *            desktops. Desktops outlive it, for the next manager.
 *   program  the uid of the desktop it names: owns windows on that desktop.
 *
 * A window appears with its first OK_WINDOW_IOC_PRESENT. The kernel allocates
 * its buffers; the program maps one with mmap(MAP_SHARED) at the returned
 * offset, draws, and presents it. From then on the buffer belongs to the
 * service until OK_WINDOW_EVENT_BUFFER_RELEASED names it. A mapping keeps the
 * descriptor's connection, and so its windows, alive until it is unmapped.
 *
 * read() returns whole events: with O_NONBLOCK EAGAIN when none is due,
 * otherwise it blocks. They describe the window's present state, so an unread
 * one is updated in place and none is ever lost.
 *
 * Errors: EPERM a role or uid the caller does not have; ENXIO no such desktop,
 * window or buffer, or the desktop has ended; EBUSY a role that is taken or a
 * buffer in use; EINVAL a malformed record; ENOSPC a limit below; ENOMEM no
 * memory.
 */

#include <stdint.h>

#define OK_WINDOW_UAPI_VERSION 1

#define OK_WINDOW_MAX_DESKTOPS 9U     /* the greeter's included */
#define OK_WINDOW_MAX_CONNECTIONS 64U /* programs per desktop */
#define OK_WINDOW_MAX_WINDOWS 64U     /* per connection */
#define OK_WINDOW_MAX_DESKTOP_WINDOWS 256U
#define OK_WINDOW_MAX_BUFFERS 3U /* per window */
#define OK_WINDOW_MAX_DAMAGE 16U
#define OK_WINDOW_MAX_EDGE 8192U     /* pixels; a buffer is at most 256 MiB */
#define OK_WINDOW_TEXT_CAPACITY 256U /* UTF-8 with its terminating zero */

#define OK_WINDOW_ROLE_MANAGER 1U
#define OK_WINDOW_ROLE_PROGRAM 2U

struct ok_window_connect
{
    uint32_t size;    /* sizeof(struct ok_window_connect) */
    uint32_t version; /* in: OK_WINDOW_UAPI_VERSION */
    uint32_t role;    /* OK_WINDOW_ROLE_* */
    uint32_t desktop; /* program: the desktop's number; manager: 0 */
    uint32_t reserved[4];
};

/* The login screen's: at most one; a slot and some buffer memory are kept for it. */
#define OK_WINDOW_DESKTOP_GREETER 1U

struct ok_window_desktop
{
    uint32_t size;    /* sizeof(struct ok_window_desktop) */
    uint32_t uid;     /* whose programs may connect */
    uint32_t flags;   /* OK_WINDOW_DESKTOP_* */
    uint32_t desktop; /* out: its number, never 0 and not reused soon */
};

#define OK_WINDOW_KIND_TOPLEVEL 1U
#define OK_WINDOW_KIND_POPUP 2U /* bound to a parent, above it, gone with it */

struct ok_window_create
{
    uint32_t size;   /* sizeof(struct ok_window_create) */
    uint32_t kind;   /* OK_WINDOW_KIND_* */
    uint32_t parent; /* popup: a window of this connection; toplevel: 0 */
    uint32_t width;  /* wanted, 1 .. OK_WINDOW_MAX_EDGE */
    uint32_t height;
    int32_t x; /* popup: relative to the parent; toplevel: must be 0 */
    int32_t y;
    uint32_t window; /* out: its number, never 0 */
    uint32_t reserved[4];
};

#define OK_WINDOW_SET_TITLE 1U
#define OK_WINDOW_SET_APPLICATION 2U
#define OK_WINDOW_SET_LIMITS 4U
#define OK_WINDOW_SET_STATE 8U

#define OK_WINDOW_STATE_MINIMIZED 1U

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
    char title[OK_WINDOW_TEXT_CAPACITY];
    char application[OK_WINDOW_TEXT_CAPACITY];
};

#define OK_WINDOW_FORMAT_XRGB8888 1U
#define OK_WINDOW_FORMAT_ARGB8888 2U /* premultiplied */

struct ok_window_buffer
{
    uint32_t size; /* sizeof(struct ok_window_buffer) */
    uint32_t window;
    uint32_t width;
    uint32_t height;
    uint32_t format; /* OK_WINDOW_FORMAT_* */
    uint32_t source; /* reserved for GPU buffers, must be 0 */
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

#define OK_WINDOW_EVENT_CONFIGURE 1U       /* values: width, height, OK_WINDOW_STATE_* */
#define OK_WINDOW_EVENT_CLOSE 2U           /* the user asked; the program decides */
#define OK_WINDOW_EVENT_BUFFER_RELEASED 3U /* values[0]: the buffer */
#define OK_WINDOW_EVENT_DISMISSED 4U       /* the user closed a popup: hidden for good, destroy it */
#define OK_WINDOW_EVENT_DESKTOP_ENDED 5U   /* window 0; every later request is ENXIO */

struct ok_window_event
{
    uint32_t size; /* sizeof(struct ok_window_event) */
    uint32_t type; /* OK_WINDOW_EVENT_* */
    uint32_t window;
    uint32_t serial; /* CONFIGURE */
    int32_t values[4];
    uint32_t reserved[4];
};

/* ioctl requests in the 'oW' group. END_DESKTOP, SHOW_DESKTOP (0: none),
 * DESTROY_WINDOW and DESTROY_BUFFER take a number by value; the others take a
 * pointer to the record. */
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

#endif
