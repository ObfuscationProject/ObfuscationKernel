/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_INPUT_H
#define OK_UAPI_INPUT_H

/*
 * Input and seat UAPI, version 1 (docs/modules/display-input.md).
 *
 * The seat lease holder reads fixed-width events from /dev/input/eventN, one
 * node per input device a driver module published. The kernel keeps a bounded
 * queue per device and counts the events it had to drop. The layout and the
 * type/code/value numbering follow the Linux evdev convention (KEY_A is 30,
 * BTN_LEFT is 0x110) so a Wayland compositor can reuse its decoding tables;
 * the numbers are nevertheless this project's UAPI.
 *
 * read() returns whole events; without O_NONBLOCK it blocks until one is
 * queued, with it EAGAIN. poll/select report POLLIN when an event is queued
 * and POLLERR to a process without the lease, whose read gets EACCES. Events
 * queued before acquisition are discarded. Delivery resumes for each device
 * once its driver reports an empty queue.
 * An absolute device (OK_INPUT_TYPE_ABS) reports positions in its own units;
 * OK_INPUT_IOC_GET_AXIS gives the range a reader scales them by.
 * Ctrl+Alt+Backspace on any seat input device makes the kernel revoke the
 * lease (OK_DISPLAY_EVENT_LEASE_REVOKED, ok/uapi/display.h).
 */

#include <stdint.h>

#define OK_INPUT_UAPI_VERSION 1

#define OK_INPUT_MAX_DEVICES 8U /* /dev/input/event0 .. event7 */

#define OK_INPUT_TYPE_SYN 0U
#define OK_INPUT_TYPE_KEY 1U
#define OK_INPUT_TYPE_REL 2U
#define OK_INPUT_TYPE_ABS 3U

#define OK_INPUT_SYN_REPORT 0U

#define OK_INPUT_REL_X 0U
#define OK_INPUT_REL_Y 1U
#define OK_INPUT_REL_WHEEL 8U

#define OK_INPUT_ABS_X 0U
#define OK_INPUT_ABS_Y 1U

#define OK_INPUT_KEY_ESC 1U
#define OK_INPUT_KEY_ENTER 28U
#define OK_INPUT_KEY_A 30U
#define OK_INPUT_KEY_SPACE 57U
#define OK_INPUT_BTN_LEFT 0x110U
#define OK_INPUT_BTN_RIGHT 0x111U
#define OK_INPUT_BTN_MIDDLE 0x112U

#define OK_INPUT_KEY_RELEASED 0
#define OK_INPUT_KEY_PRESSED 1
#define OK_INPUT_KEY_REPEATED 2

#define OK_INPUT_DEVICE_NAME_CAPACITY 32U

struct ok_input_event
{
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC when the kernel took it from the driver */
    uint16_t type;         /* OK_INPUT_TYPE_* */
    uint16_t code;         /* key code or axis */
    int32_t value;         /* 0/1/2 for keys, delta for REL, position for ABS */
};

struct ok_input_device_info
{
    uint32_t size;         /* sizeof(struct ok_input_device_info) */
    uint32_t version;      /* OK_INPUT_UAPI_VERSION */
    uint32_t capabilities; /* bit (1 << OK_INPUT_TYPE_*) per event type */
    uint32_t queue_capacity;
    uint32_t dropped; /* events dropped since the device was attached */
    uint32_t queued;  /* events waiting to be read */
    uint32_t reserved[2];
    char name[OK_INPUT_DEVICE_NAME_CAPACITY]; /* the driver's device, e.g. "virtio-input0" */
};

/* The range of one absolute axis (public UAPI 0.19.0). The caller sets size
 * and axis; the kernel fills the rest: positions run from minimum to maximum,
 * both included and minimum < maximum. ENOENT: the device does not report
 * the axis. No lease is needed. A kernel older than 0.19.0 answers ENOTTY. */
struct ok_input_axis_info
{
    uint32_t size; /* sizeof(struct ok_input_axis_info) */
    uint32_t axis; /* in: OK_INPUT_ABS_* */
    int32_t minimum;
    int32_t maximum;
    uint32_t resolution;  /* units per millimetre, 0 when the device does not say */
    uint32_t reserved[3]; /* 0 */
};

#define OK_INPUT_IOC_GET_INFO 0x6f490001U
#define OK_INPUT_IOC_GET_AXIS 0x6f490002U

/* Seat leases (/dev/seat0): one process owns display scanout and input
 * delivery at a time. ACQUIRE fails with EBUSY while another live process
 * holds the lease. RELEASE and exit give it back even if the kernel must
 * retry blanking or deactivating a display. A caller without the lease gets
 * EAGAIN from RELEASE while the last picture of an ended lease can still be
 * on a display, and EACCES when none can. */
#define OK_SEAT_UAPI_VERSION 1

struct ok_seat_lease
{
    uint32_t size;       /* sizeof(struct ok_seat_lease) */
    uint32_t version;    /* OK_SEAT_UAPI_VERSION */
    uint32_t seat;       /* 0 = seat0, the only seat */
    uint32_t flags;      /* reserved, must be 0 */
    uint64_t generation; /* out: lease generation, increases with every acquisition */
};

#define OK_SEAT_IOC_ACQUIRE 0x6f530001U
#define OK_SEAT_IOC_RELEASE 0x6f530002U

#endif
