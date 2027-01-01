/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_AUDIO_H
#define OK_UAPI_AUDIO_H

#include <stdint.h>

/* Native-endian control records. Set size and version, clear reserved fields.
 * One write is exactly 960 interleaved left/right S16LE frames. */
#define OK_AUDIO_UAPI_VERSION 1U
#define OK_AUDIO_S16LE 1U
#define OK_AUDIO_RATE 48000U
#define OK_AUDIO_CHANNELS 2U
#define OK_AUDIO_PERIOD_FRAMES 960U
#define OK_AUDIO_PERIOD_BYTES 3840U
#define OK_AUDIO_PERIODS 6U
#define OK_AUDIO_TARGET 5U
#define OK_AUDIO_REFILL 3U

#define OK_AUDIO_ACQUIRED 1U
#define OK_AUDIO_CONFIGURED 2U
#define OK_AUDIO_PREPARED 3U
#define OK_AUDIO_RUNNING 4U
#define OK_AUDIO_DRAINING 5U
#define OK_AUDIO_XRUN 6U

struct ok_audio_info
{
    uint32_t size;
    uint32_t version;
    uint64_t session;
    uint32_t active;
    uint32_t format;
    uint32_t rate;
    uint32_t channels;
    uint32_t period_frames;
    uint32_t periods;
    uint32_t target;
    uint32_t refill;
    char name[48];
    uint32_t reserved[2];
};

/* Root session control. Send GET_INFO.session + 1, active 0 to lock.
 * After a stale request, read back and revalidate the decision. */
struct ok_audio_session
{
    uint32_t size;
    uint32_t version;
    uint64_t generation;
    uint32_t active;
    uint32_t reserved;
};

/* ACQUIRE takes the session from GET_INFO and returns generation.
 * Supply both values to every subsequent control. */
struct ok_audio_lease
{
    uint32_t size;
    uint32_t version;
    uint64_t session;
    uint64_t generation;
    uint32_t reserved[2];
};

struct ok_audio_config
{
    uint32_t size;
    uint32_t version;
    uint64_t session;
    uint64_t generation;
    uint32_t format;
    uint32_t rate;
    uint32_t channels;
    uint32_t period_frames;
    uint32_t periods;
    uint32_t reserved;
};

/* Published consumption only. With this flag completed_frames is a lower
 * bound. Unresolved frames are excluded from discarded_frames too.
 * The next PREPARE starts exact with fresh frame totals. */
#define OK_AUDIO_POSITION_UNCERTAIN 1U

struct ok_audio_status
{
    uint32_t size;
    uint32_t version;
    uint64_t session;
    uint64_t generation;
    uint64_t epoch;
    uint64_t submitted_frames;
    uint64_t completed_frames;
    uint64_t discarded_frames;
    uint64_t underruns; /* Reserved, zero. */
    uint64_t missed_refills;
    uint64_t timestamp_ns;
    uint32_t state;
    uint32_t queued_periods;
    uint32_t available_periods;
    uint32_t latency_frames; /* UINT32_MAX if unknown */
    uint32_t error;          /* positive errno, 0 if healthy */
    uint32_t flags;          /* output, OK_AUDIO_POSITION_UNCERTAIN */
};

#define OK_AUDIO_IOC_GET_INFO 0x6f410001U
#define OK_AUDIO_IOC_ACQUIRE 0x6f410002U
#define OK_AUDIO_IOC_CONFIGURE 0x6f410003U
#define OK_AUDIO_IOC_PREPARE 0x6f410004U
#define OK_AUDIO_IOC_START 0x6f410005U
#define OK_AUDIO_IOC_GET_STATUS 0x6f410006U
#define OK_AUDIO_IOC_DRAIN 0x6f410007U
#define OK_AUDIO_IOC_DROP 0x6f410008U
#define OK_AUDIO_IOC_RELEASE 0x6f410009U
#define OK_AUDIO_IOC_SESSION 0x6f41000aU

#endif
