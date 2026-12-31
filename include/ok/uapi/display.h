/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_DISPLAY_H
#define OK_UAPI_DISPLAY_H

/*
 * Display UAPI, version 2 (docs/modules/display-input.md). Fixed-width records
 * with a size prefix; no pointers, no C++ types, the same layout on every
 * profile.
 *
 * A seat lease holder (ok/uapi/input.h, /dev/seat0) opens /dev/displayN,
 * queries the mode, allocates dumb buffers, maps them with mmap(MAP_SHARED) at
 * the returned offset on the same descriptor, draws, and presents them. The
 * kernel copies a presented buffer into the scanout of the display driver (an
 * ObfuscationOS driver module) and reports the vblank sequence on which the
 * flip is latched. While this display is retiring from a previous lease,
 * PRESENT and SET_MODE return EAGAIN without changing the display.
 *
 * Ownership: a buffer belongs to the process that created it; only that
 * process can map or destroy it. Presenting and reading events require the
 * seat lease except for a pending LEASE_REVOKED on that display. It stays
 * readable across acquisition until consumed or the former holder exits.
 * A process's buffers are destroyed and its lease is released
 * when it exits; mappings already made keep their pages until unmapped.
 *
 * Pixels: OK_DISPLAY_FORMAT_XRGB8888 is one native-endian 32-bit word per
 * pixel, 0x00RRGGBB, rows `pitch` bytes apart.
 *
 * Vblank: backends without a hardware vblank (ramfb, 2D virtio-gpu) report
 * OK_DISPLAY_MODE_SOFTWARE_VBLANK; their sequence counts refresh periods of
 * CLOCK_MONOTONIC. Sequence N starts at N * 10^12 / refresh_mhz ns rounded
 * up to a whole nanosecond. WAIT_VBLANK returns EOVERFLOW if that timestamp
 * does not fit in uint64_t.
 */

#include <stdint.h>

#define OK_DISPLAY_UAPI_VERSION 2

/*
 * Device numbers. Version 2 moved /dev/displayN from 226:N (Linux's DRM
 * major, which now belongs to /dev/dri) to OK_DISPLAY_NODE_MAJOR:N, a major
 * of Linux's local/experimental range. Records and requests are unchanged.
 */
#define OK_DISPLAY_NODE_MAJOR 240U

#define OK_DISPLAY_FORMAT_XRGB8888 1U
#define OK_DISPLAY_FORMAT_ARGB8888 2U /* reserved; no backend scans out alpha */

#define OK_DISPLAY_MAX_DEVICES 4U /* /dev/display0 .. /dev/display3 */
#define OK_DISPLAY_MAX_MODES 8U
#define OK_DISPLAY_MAX_BUFFERS 16U /* dumb buffers in the whole system */
#define OK_DISPLAY_NAME_CAPACITY 32U

#define OK_DISPLAY_MODE_SOFTWARE_VBLANK 1U

struct ok_display_mode
{
    uint32_t size; /* sizeof(struct ok_display_mode) */
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz; /* 60000 = 60 Hz */
    uint32_t format;      /* OK_DISPLAY_FORMAT_* */
    uint32_t flags;       /* OK_DISPLAY_MODE_* */
    uint32_t reserved[2];
};

struct ok_display_info
{
    uint32_t size;    /* sizeof(struct ok_display_info) */
    uint32_t version; /* OK_DISPLAY_UAPI_VERSION */
    uint32_t mode_count;
    uint32_t active_mode;
    uint32_t max_buffers;
    uint32_t buffers; /* buffers allocated on this display */
    uint32_t reserved[2];
    char name[OK_DISPLAY_NAME_CAPACITY]; /* the driver's device, e.g. "virtio-gpu0" */
    struct ok_display_mode modes[OK_DISPLAY_MAX_MODES];
};

struct ok_display_buffer_request
{
    uint32_t size;   /* sizeof(struct ok_display_buffer_request) */
    uint32_t width;  /* 1 .. active mode width */
    uint32_t height; /* 1 .. active mode height */
    uint32_t format; /* OK_DISPLAY_FORMAT_XRGB8888 */
    uint32_t flags;  /* reserved, must be 0 */
    uint32_t handle; /* out: buffer handle, nonzero */
    uint32_t pitch;  /* out: bytes per row */
    uint32_t reserved;
    uint64_t length; /* out: mmap length in bytes, whole pages */
    uint64_t offset; /* out: mmap offset on the display descriptor */
};

struct ok_display_present
{
    uint32_t size;     /* sizeof(struct ok_display_present) */
    uint32_t handle;   /* buffer to scan out */
    uint32_t flags;    /* OK_DISPLAY_PRESENT_* */
    uint32_t scene;    /* window compositor: GET_SCENE serial, otherwise zero. Stale scene: EAGAIN. */
    uint64_t sequence; /* out: vblank sequence the flip is latched on */
};

#define OK_DISPLAY_PRESENT_WAIT_VBLANK 1U /* block until the flip's vblank */
#define OK_DISPLAY_PRESENT_EVENT 2U       /* queue an OK_DISPLAY_EVENT_VBLANK for it */

struct ok_display_vblank
{
    uint32_t size;         /* sizeof(struct ok_display_vblank) */
    uint32_t flags;        /* reserved, must be 0 */
    uint64_t sequence;     /* in: target sequence, 0 = the next one; out: the one waited for */
    uint64_t timestamp_ns; /* out: CLOCK_MONOTONIC start of that sequence */
};

#define OK_DISPLAY_EVENT_VBLANK 1U
#define OK_DISPLAY_EVENT_LEASE_REVOKED 2U
/* The display shows another mode. No VBLANK follows for a present before it, and
 * an unread event before it is gone: present again, with a buffer of the new size. */
#define OK_DISPLAY_EVENT_MODE_CHANGED 3U

/* read() on a display descriptor returns whole events; EAGAIN when none is due. */
struct ok_display_event
{
    uint32_t size; /* sizeof(struct ok_display_event) */
    uint32_t type; /* OK_DISPLAY_EVENT_* */
    uint64_t sequence;
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC */
    uint32_t data;         /* VBLANK: the presented buffer handle; MODE_CHANGED: the mode's index */
    uint32_t reserved;
};

/* ioctl requests in the 'oD' group. DESTROY_BUFFER and SET_MODE take their
 * argument by value (SET_MODE: an index into ok_display_info.modes, lease
 * holder only; it queues OK_DISPLAY_EVENT_MODE_CHANGED); the others take a
 * pointer to the record. Display descriptors are readable for poll/select
 * when an event is due; a read without O_NONBLOCK blocks until one is. */
#define OK_DISPLAY_IOC_GET_INFO 0x6f440001U
#define OK_DISPLAY_IOC_CREATE_BUFFER 0x6f440002U
#define OK_DISPLAY_IOC_DESTROY_BUFFER 0x6f440003U
#define OK_DISPLAY_IOC_PRESENT 0x6f440004U
#define OK_DISPLAY_IOC_SET_MODE 0x6f440005U
#define OK_DISPLAY_IOC_WAIT_VBLANK 0x6f440006U

#endif
