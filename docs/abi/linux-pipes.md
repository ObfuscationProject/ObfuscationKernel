# Linux pipe adaptation

Admit Linux pipe/pipe2 on all ten retained Linux profiles, using Linux 6.13.4
number/flag definitions and musl 1.2.5 call conventions. MIPS O32 and N64 pipe
returns its descriptors in v0/v1 with the existing a3 error indication; it has
no user pointer. Every other present pipe syscall and every pipe2 syscall
uses an eight-byte target-endian array of two 32-bit descriptors.

Pipe allocation, endpoint state, blocking, EOF, descriptor duplication, fork
references, close-on-exec and teardown remain owned by native POSIX/scheduler
services. The adapter checks flags, reserves resources, then copies the target
pair through the checked user boundary. Copy failure closes both endpoints
before returning. There is no intervening scheduling point or userspace observer.
Linux int flags are normalized to 32 bits.

## Capacity and metadata

Ordinary pipes have a 4096-byte inline page. With the native page pool
attached, the default capacity is 65536 bytes. The scheduler budgets
32 full pipes' worth of additional capacity per creating UID. Further
pipes start with the inline page. Extra pages come from the pool on
write and return as their bytes drain. The fixed ring modulus keeps
buffered data in order across a resize. Without a pool the capacity is
4096 bytes.

`F_GETPIPE_SZ` reads the shared limit. `F_SETPIPE_SZ` rounds up to a power
of two from 4096 through 65536. A shrink below occupancy fails with
`EBUSY` and growth beyond the limit or budget with `EPERM`. A write of
at most PIPE_BUF (4096) reserves space for the whole request before
publishing any byte. Larger writes can commit a prefix. FIONREAD copies
the unread byte count to a target int. FIONBIO changes O_NONBLOCK on
the open description, including its duplicates and inherited descriptors.
Every open file takes it, sockets and terminals included, as in Linux.
It updates only that bit in the shared atomic status word. F_GETFL decodes
one snapshot, and pipe I/O checks the same word before parking.

Both ends report the same FIFO inode, mode 0600 and creator UID/GID.
The Linux adapter encodes this metadata through statx and the existing
kernel-stat layouts. Hosted tests cover the ten codecs and mock user
copies. Guest probes must check signal delivery and actual musl calls.

Admission preserves Linux error precedence: invalid flags first, global pipe/
open-description capacity (ENFILE), per-process fd capacity (EMFILE), then checked
copyout (EFAULT). Common native allocation reports distinct capacity statuses
without publishing any state on admission failure. Hosted combined-failure
cases and an actual parent/child global-pressure handshake exercise this order.
Packet-mode O_DIRECT and notification-pipe O_EXCL remain rejected. A nonempty write
without a reader returns EPIPE. An empty write succeeds.
