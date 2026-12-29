# UNIX socket names, streams and datagrams

Private Kernel SDK ABI 62 introduced AF_UNIX pathname streams for the
native ABI and direct Linux syscall bridge. The stream profile is `bootcpu-ram-pathname-stream-owned-queue-direct-v1`.

The kernel retains all ten architecture profiles: i386, x86_64, aarch64, arm32,
rv64, rv32, loongarch64, mips, mips64 and ppc. Linux address, option and credential
codecs use static profile selection and target byte order. This codec coverage
does not imply static-musl userland execution on ten architectures. ObfuscationOS
currently supplies musl userland for x86_64, aarch64, rv64 and loongarch64.

## Namespace and permissions

A socket pathname is a VFS socket node on RAM or durable ext4. Bind uses
the caller's effective identity, resolver search permissions, parent write and
search permissions, umask, and inherited setgid group. Connect checks resolver
search permissions and write permission on the socket node. Unsupported provider
socket creation is rejected before any provider create callback.

Pathname bind reserves the endpoint under `ofd_table` before creating the
node. A competing bind, autobind or connect cannot use the reserved
endpoint. Failure releases the reservation.

The scheduler binding owns a move-only token that retains the socket node and
pins its mount attachment. It does not repurpose the transport open description's
node field. Unlink removes the name while existing connected streams continue;
rebinding the same text creates a new node identity. Final binding cleanup cannot
remove a later binding. Final listener close leaves a stale socket node until
unlink. Connecting to that node returns connection-refused, while a missing
pathname returns no-entry. A pinned mount cannot be detached.

ObfuscationOS owns the volatile runtime namespace policy. Its boot storage module
attaches an owned RAM filesystem at `/run`, creates `/run/user`, and creates
`/run/user/1000` with mode 0700 and owner 1000. The OS consumes an explicitly
validated architecture- and mode-specific exported SDK; its build does not
compile kernel source.

## Linux datagrams

The direct Linux socket calls and `socketpair` accept `SOCK_DGRAM` on all
ten profiles. MIPS uses type 1 and the other profiles use type 2. A
datagram socket can bind a pathname or an abstract name. A connected
sender keeps the destination endpoint and its generation. `sendto` and
`sendmsg` may override the destination for a single message. Connecting
to `AF_UNSPEC` clears it. A connected receiver accepts only its peer.

Each receiver owns one ring with 4096 payload bytes and eight message
records, including empty messages. Each record holds the sender's name,
credentials and up to eight passed descriptors. A larger payload fails
with `EMSGSIZE`. A full queue makes the sender wait on the receiver's
write channel or returns `EAGAIN` for `O_NONBLOCK` or `MSG_DONTWAIT`.
A closed receiver wakes senders. A stale connected destination fails with
`ECONNREFUSED` and is cleared. A later unaddressed send returns `ENOTCONN`.
A new binding cannot inherit the old connection.

One receive takes one record. A short buffer discards the tail unless
`MSG_PEEK` is set. `recvmsg` reports `MSG_TRUNC` for a short payload and
`MSG_CTRUNC` for lost control data. With input `MSG_TRUNC` both receive
calls return the full payload length. Names are copied up to capacity and
their full length is reported, zero for an unnamed sender. The descriptor
reservations and queue preview commit together after user copies succeed.

## Stream connections and ownership

There are 512 endpoint owners. A listener queues as many children as `listen`
asked for, at least one and at most 16 (`sched::max_unix_backlog`). The
512 transport buffers, shared with pipes and socket pairs, limit connected pairs
to 256. A buffer's page is allocated with the first use of its slot and kept. The last 32 of each, and the last 64 of the 4096 open file descriptions,
are claimed only by a caller whose effective uid is below 1000: root and the
system services. An ordinary user's programs therefore get `ENFILE` while the
greeter can still connect to sessiond. The reserve is shared by all programs of
uid 0, an administrator's session included. After a refusal the next process
exit prints `OK_NATIVE_OPEN_TABLES` with each table's used/peak/refused counts.
Each connection creates a canonical server open description before accept.
After allocation, connect rechecks the listener generation and its live
description under `ofd_table` before inheriting options or queuing the
child. A retired listener yields ECONNREFUSED even if its description
slot has been reused. The listening queue owns that child, so the client
may send payload and SCM_RIGHTS before accept and then close its endpoint. Existing rights ownership and graph collection include
listener-to-child queue edges and child-to-queued-rights edges. Listener teardown
removes those classifications before callbacks and releases pending payload and
rights. Repeated queue and rights cycles must return ownership to baseline.

Accept reserves a descriptor slot and a queue token. User output is copied while
the reservation remains uncommitted. Refused output cancels the reservation and
leaves the same canonical child queued for a later accept. The peer address on accept and recvfrom is the client's
bound name, or just the two-byte family for an unnamed peer. Getsockname and
getpeername use the same address codec. Truncation returns the full length
in the caller's socklen. An unconnected getpeername returns `ENOTCONN`.

A pathname ends at the first NUL or at the supplied length. An abstract
name starts with a NUL and includes all bytes after it, including any further
NULs, up to 108 name bytes. The scheduler holds the binding until the last
reference to its owner goes away. Accepted children keep a copy of the name.
A family-only bind allocates an abstract name with five hexadecimal digits.
An unnamed client with SO_PASSCRED gets such a name on connect.

Listen, connect and socketpair snapshot the kernel PID and effective UID
and GID. SO_PEERCRED returns three target-endian 32-bit fields, or
`(0, -1, -1)` without a peer. SO_TYPE reports the profile's stream or datagram
type. SO_ERROR reports zero pending error. SO_DOMAIN returns AF_UNIX and SO_PROTOCOL returns zero.
SO_SNDBUF and SO_RCVBUF store doubled, clamped buffer
requests per open description. The transport still has a 4096-byte ring per
direction. A blocking sendmsg or recvmsg waits like
send and recv, and recvmsg reports the peer's name. A name given to sendmsg on
a stream returns EISCONN. SO_REUSEADDR is stored and read back
and has no other effect: a name in use still returns EADDRINUSE. SO_PASSCRED causes recvmsg to put SCM_CREDENTIALS before SCM_RIGHTS.
The kernel tracks up to 16 consecutive runs of sender PID and real UID/GID
per ring. A full table applies backpressure. A receive reporting credentials
stops at a change of sender. Short control buffers set MSG_CTRUNC.

SHUT_WR stops sends with EPIPE and gives the peer EOF after queued data.
SHUT_RD does the same in the reverse direction. SHUT_RDWR closes both
directions. The calls wake parked readers and writers and preserve queued
rights and endpoint references until consumption or close. A listener with
read shutdown drains its queue, then accept returns EINVAL. Committing
the last prepared child wakes other acceptors to observe that result.
Poll reports read shutdown as readable and full shutdown as hangup.
A Linux stream with a closed send direction reports writable even with
a full buffer, since a send can return EPIPE immediately. Nonempty Linux
sends that return EPIPE generate SIGPIPE unless MSG_NOSIGNAL is set.
This includes flagged sendto and sendmsg.

The marshaller retains the original canonical open description before copied
input or output and rechecks the PID and descriptor installation after callbacks.
Closing and replacing a descriptor during a copied callback cannot redirect an
operation to the replacement description.

## Limits and evidence

On a socket with `O_NONBLOCK`, an accept without a queued connection and a
connect to a full queue return would-block. Otherwise they wait. The accepting
thread parks on the listener's read channel. A connector watches both the
listener and the client by description (`unix_connect_wait_key`). A committed
accept, listener close or backlog increase that makes room wakes the listener
channel. A parked connect keeps the client's descriptor number, open
description and installation token. Before redispatch, a closed or replaced
descriptor returns `EBADF`, even if a sibling reinstalled the same description.
Connecting a shared client wakes its channel. A caller waiting on another
full listener with the original descriptor retries and gets `EISCONN`.
Each full-backlog attempt returns its own key, even when callers share a
client description. If the retry selects another listener, the caller cancels
the old ticket and resumes on its CPU before linking on the new channel.
A closed listener refuses the connect. A wake retries the call, so one
waiter succeeds and the others wait on. If two threads accept at once,
the second waits for the first to finish.

A signal ends the wait with `EINTR`, or restarts the call when its handler has
`SA_RESTART`, as for a pipe read. The same holds for a waiting `sendto` and
`recvfrom`. Plain connected stream transfers use the pipe continuations.
Pathname calls that park for redispatch bind the original channel and ticket
together, even when readiness wins before binding. The wait has no timeout.
`SO_SNDTIMEO` and `SO_RCVTIMEO` are unsupported on these sockets.

Seqpacket and explicit user-supplied
SCM_CREDENTIALS are unsupported. Legacy socketcall selector 15 accepts
getsockopt on Unix sockets. Legacy pathname operations remain unsupported.

The hosted VFS, scheduler and syscall suites exercise real implementation state,
including all ten target-endian codec profiles. The Debug kernel test point is an
ownership model. These tests do not prove native traps, address-space isolation,
hardware, SMP, shutdown or power-loss behavior.
`scripts/test_unix_pathname_models.py` builds and runs them. The hosted module-file signal
and blocking pipe write tests also exercise UNIX stream binding and restart.
ObfuscationOS `scripts/test_unix_waits.py` tests waits, signals and competing
clients and acceptors on several guest CPUs.

The separate native and static-musl probes fork before creating sockets; the
client execs a new image before creating its endpoint. They check actual peer
process credentials, preaccept payload and duplicate rights, shared file offset,
and descriptor close-on-exec. Their source and packaging are preparation until
root-owned build and guest receipts qualify them. The guest driver runs each
personality twice and records its serial and offline filesystem checks separately
from hosted models.

Linux constants come from the pinned musl 1.2.5 archive recorded in
`linux-unix-pathname-source.json`. Declaration and SDK admission checks do not
execute syscalls or load code.
