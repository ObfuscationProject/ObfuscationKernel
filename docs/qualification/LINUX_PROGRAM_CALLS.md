# Linux program calls and exec13 follow-up

## Model scope

Run the hosted Linux file I/O equivalence test. Its program call cases
exercise the Linux register, stack and user-copy adapters on i386, x86_64,
aarch64, arm32, rv64, rv32, loongarch64, mips, mips64 and ppc. The batch
model exercises UDP, Unix datagrams and streams, TCP loopback and a
pending handshake. It checks zero and malformed receive timeouts, a
retry without a restart origin, a reader draining a short Unix write,
reset reporting and MIPS result registers. The hosted TCP immediate
runtime model checks socket deadlines across retries and SIGPIPE with
and without MSG_NOSIGNAL. The module file signal model checks restart
and interruption of a blocked batch with a captured syscall origin.
The TCP binding and UDP models cover backlog selection, active port
sharing and UDP peer affinity. These models do not trap from user mode.

The ext4 concurrency model uses two hosted CPUs and a common provider
gate independent of Linux word size. It holds one update open, observes
the competing writer spinning, then verifies the resulting data.
No new ext4 admission algorithm is needed. The current gate already waits
on an owner on another CPU. Same-CPU recursion must still fail.

The Linux references for the boundary cases are
[getrlimit](https://man7.org/linux/man-pages/man2/getrlimit.2.html),
[execve](https://man7.org/linux/man-pages/man2/execve.2.html),
[socket options](https://man7.org/linux/man-pages/man7/socket.7.html),
[IP_PKTINFO](https://man7.org/linux/man-pages/man7/ip.7.html),
[sendmmsg](https://man7.org/linux/man-pages/man2/sendmmsg.2.html),
[recvmmsg](https://man7.org/linux/man-pages/man2/recvmmsg.2.html),
[copy_file_range](https://man7.org/linux/man-pages/man2/copy_file_range.2.html),
[close_range](https://man7.org/linux/man-pages/man2/close_range.2.html),
[statx](https://man7.org/linux/man-pages/man2/statx.2.html),
[rename](https://man7.org/linux/man-pages/man2/rename.2.html),
[access](https://man7.org/linux/man-pages/man2/access.2.html),
[readv](https://man7.org/linux/man-pages/man2/readv.2.html),
[memfd_create](https://man7.org/linux/man-pages/man2/memfd_create.2.html)
and [prctl](https://man7.org/linux/man-pages/man2/prctl.2.html).
The route dump follows musl 1.2.5's network enumeration, send and recv
wrappers and profile headers. No Linux source is required.

## exec13 review

| Finding | Current handling |
| --- | --- |
| Locked eventfd, seat or socket call sees two descriptions | `binds_route_pin` already excludes those locked routes. The eventfd and TCP replacement cases exercise the second lookup. |
| Fresh vectored module transfer with siblings | The module check in `route_descriptor` precedes node checks. The handler receives the chosen description. |
| Parked module read, module mmap | `resume_module_read` already checks the handle. The new callback window drops the big kernel lock around the driver and restores it on return. |
| ioctl after a sibling replaces the slot | The Linux forwarder, native module lookup and display lookup use the bound POSIX pin. The test closes the slot before dispatching through the retained pin. |
| A locked descriptor becomes a module while the caller waits | A socket route rechecks for a driver before taking the network gate. The same callback window covers locked dispatch through other descriptor kinds. |
| PPC child stack, queued stop and command line | Retain the child frame setup, fork stop check and single task snapshot for the file route. |
| Affinity kick, retiring sibling and departed parent | Retain scheduler placement, thread retirement and parent lifetime checks. |
| Thread counts, switch totals, clock and remote occupant | Retain task-locked thread counts, offline CPU totals and sequence-protected per-CPU accounting and identity. |

## SDK boundary

Keep ABI 105 in this worktree. At integration rebuild both sides of the
SDK boundary together with the planned ABI bump. Layouts affected directly
or through embedded records include the following C++ types.

- `sched::ResourceLimits`, `ProcessResources`, `ThreadControlBlock`,
  `ProcessControlBlock`, `OpenFileDescription`, `DescriptionStore::Page`,
  `DescriptionStore`, `SchedulerState`, `BasicScheduler` and its Scheduler
  alias. The inline-PCB form of `BasicProcessSlot` embeds the changed PCB.
  The kernel's external-PCB form holds a pointer. `SocketProvider` gains
  a route value. `ProcessCharges` now names `UidCharges<max_processes>`.
- `net::NativeUdpOptions`, `NativeUdpDatagram`, `NativeUdpService::Datagram`,
  `NativeUdpService::Socket`, `NativeUdpService`, `TcpSocketOptions`,
  `TcpStreamSnapshot`, `NativeTcpStreamService::Stream`,
  `NativeTcpStreamService`, `tcp::EndpointTable::ConnectionSlot`,
  `tcp::EndpointTable::ListenerSlot` and `tcp::EndpointTable`.
- `posix::FileStatus`, `posix::PosixService`, `abi::linux_user::UdpRequest`
  and `Kernel`. New records are `sched::RouteDump`, `sched::UidCharges`,
  `abi::linux_user::BatchNumbers` and `user::linux_bootstrap::RouteReply`.
  No C UAPI structure or module ABI number changes.

## Guest checks

Build and boot each profile and verify the paired OS consumes the matching
SDK. Run musl interface discovery before and after configuring the NIC.
Check mixed-user listeners, real traffic and retransmits, UDP ancillary
data, timeout expiry, signals and fd replacement during a blocked batch.
Exercise an unprivileged login over its task limit, a threaded fork and
exec, and multi-process descriptor exhaustion. Run concurrent ext4 writes,
renames and sync across CPUs. Have a driver wait on a CPU 0 worker during
read retry and mmap while another thread changes descriptors. Include the
PPC stack and MIPS delay-slot cases. Keep receipts in ObfuscationEvidence.
