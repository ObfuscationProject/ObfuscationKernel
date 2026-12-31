/*
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#ifndef OK_UAPI_EVENT_QUEUE_H
#define OK_UAPI_EVENT_QUEUE_H

/*
 * Event queue UAPI (docs/modules/event-queue.md): submit operations, collect
 * their answers and sleep for the next one with a single call on
 * /dev/events. Native-endian, fixed-width fields have the same layout on
 * every profile. Align every record to 8 bytes, also on i386.
 *
 * Open the node read-write, then EQ_SETUP once. The descriptor belongs to the
 * opening process: it closes on exec, a fork does not inherit it and a Unix
 * socket does not carry it. The ioctl request is EQ_COMMAND plus the ordinal.
 *
 * Every accepted operation gives exactly one final answer. Keep its buffer,
 * and whatever the label names, until that answer arrives. That holds after
 * a cancellation too.
 */

#include <stdint.h>

#define EQ_COMMAND 0x6f510000U
#define EQ_VERSION 1U

enum eq_command
{
    EQ_SETUP = 1,   /* eq_setup: exact depth or failure, once. */
    EQ_QUERY,       /* eq_info */
    EQ_ENTER,       /* eq_batch: a count and EQ_KICKED..EQ_END, or a negative error. */
    EQ_CANCEL,      /* eq_value: an operation id. */
    EQ_KICK,        /* eq_value 0: wakes the waiter, or the next one. */
    EQ_SHUTDOWN,    /* eq_value 0: no more submissions, live work is cancelled. */
    EQ_DISABLE,     /* eq_value 0: no queue in this process or its children again. */
    EQ_MAKE_SENDER, /* This and the rest are reserved: EOPNOTSUPP. */
    EQ_POST,
    EQ_REGISTER,
    EQ_UNREGISTER,
    EQ_PROVIDE,
    EQ_WITHDRAW
};

enum eq_opcode
{
    EQ_WATCH = 1, /* aux: EQ_IN, EQ_OUT, EQ_RDHUP. The answer is the ready mask, once. */
    EQ_ACCEPT,    /* A listening TCP socket. The answer is a nonblocking, close-on-exec fd. */
    EQ_RECV,      /* addr, len on a TCP stream. 0 is the end of the stream. */
    EQ_SEND,      /* addr, len on a TCP stream. May send less than len. */
    EQ_CONNECT,   /* This and the rest are reserved: EOPNOTSUPP. */
    EQ_READ,
    EQ_WRITE,
    EQ_PREAD,
    EQ_PWRITE,
    EQ_SYNC,
    EQ_SENDV,
    EQ_RECVFROM,
    EQ_SENDTO,
    EQ_TIMER,
    EQ_CHILD,
    EQ_JOB
};

/* eq_op flags. Only EQ_NOSIGNAL is supported: a send never raises SIGPIPE. */
enum
{
    EQ_LINK = 1,
    EQ_MULTI = 2,
    EQ_FIXED = 4,
    EQ_POOL = 8,
    EQ_NOSIGNAL = 16
};

/* EQ_WATCH masks. EQ_HUP and EQ_ERR are reported without a request. */
enum
{
    EQ_IN = 1,
    EQ_OUT = 2,
    EQ_RDHUP = 4,
    EQ_HUP = 8,
    EQ_ERR = 16,
    EQ_PRI = 32
};

/* eq_result flags. */
enum
{
    EQ_MORE = 1,
    EQ_BUFFER = 2,
    EQ_TRUNC = 4,
    EQ_MESSAGE = 8
};

/* The result of EQ_ENTER. Any nonnegative one means the whole batch was accepted. */
enum
{
    EQ_COUNT = 65535,    /* Answers written. */
    EQ_KICKED = 1 << 16, /* Consumes the pending kick. */
    EQ_AGAIN = 1 << 17,  /* Work is due: enter again without sleeping. */
    EQ_INTR = 1 << 18,   /* A signal ended the sleep after the batch was accepted. */
    EQ_FAULT = 1 << 19,  /* The batch was accepted, its answers could not be written. */
    EQ_END = 1 << 20     /* Shut down, and the last answer was taken. */
};

#define EQ_MAX_DEPTH 1024U
#define EQ_MAX_BATCH 64U
#define EQ_MAX_BYTES 1048576U

struct eq_prefix
{
    uint32_t size;    /* The size of the whole record. */
    uint16_t version; /* EQ_VERSION */
    uint16_t flags;   /* 0 */
};

struct eq_setup
{
    struct eq_prefix h;
    uint32_t depth; /* 1..EQ_MAX_DEPTH: operations running or answered but not taken. */
    uint32_t zero;
};

struct eq_info
{
    struct eq_prefix h;
    uint64_t ops;      /* Bit `op` for each supported opcode. */
    uint64_t features; /* 0 */
    uint32_t depth;    /* Of this queue, or the maximum before EQ_SETUP. */
    uint32_t batch_max;
    uint32_t byte_max; /* One transfer moves at most this much. */
    uint32_t pin_pages;
};

struct eq_value
{
    struct eq_prefix h;
    uint64_t value;
};

struct eq_op
{
    uint64_t id;        /* Greater than every id this queue accepted before. */
    uint64_t user_data; /* Returned unchanged. */
    uint64_t deadline;  /* CLOCK_MONOTONIC in nanoseconds, 0 for none. */
    uint64_t addr;
    uint64_t offset;
    uint64_t arg;
    uint32_t len;
    uint32_t aux;
    int32_t fd;
    uint16_t op;
    uint16_t flags;
};

struct eq_result
{
    uint64_t id;
    uint64_t user_data;
    int64_t result; /* Negative: an OK_E* number of <ok/uapi/syscall.h>, on every profile. */
    uint32_t flags;
    uint32_t extra;
};

struct eq_batch
{
    uint32_t size; /* sizeof(struct eq_batch) */
    uint16_t version;
    uint16_t flags; /* 0 */
    uint32_t n;     /* Operations at sq, at most EQ_MAX_BATCH. */
    uint32_t cap;   /* Room for answers at cq. 0 submits only. */
    uint64_t sq;
    uint64_t cq;
    uint64_t until; /* CLOCK_MONOTONIC, 0: do not sleep, UINT64_MAX: no limit. */
};

#endif
