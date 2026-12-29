# Astra 4 syscall and IPC cost

## Measurement boundary

The input is the caller's x86_64 release run on one CPU. Each row counts
instructions for a **whole benchmark operation**. The implementation notes
below follow the paths in the source. Hosted work counts cannot tell how
many instructions a guest saves.

| Operation | Kernel baseline | Linux 6.13 | Guest target |
| --- | ---: | ---: | ---: |
| getpid | 1,270 | 342 | < 900 |
| clock_gettime syscall | 1,560 | 466 | < 1,000 |
| Empty private futex wake | 1,393 | 546 | < 1,000 |
| Block and restore signal mask | 3,418 | 832 | < 1,600 |
| One-byte pipe write and read | 7,334 | 2,283 | < 4,000 |
| UDP 64 bytes | 30,677 | 10,644 | < 16,000 |
| TCP 64 bytes | 37,275 | 19,182 | < 25,000 |
| Self-signal and handler return | 16,214 | 4,395 | < 10,000 |
| UNIX stream 4 KiB | 23,556 | 18,084 | regression control |
| pread 4 KiB | 10,897 | 5,379 | regression control |

Check every case against the 1% regression ceiling, including the
[readiness and file lifetime](astra-pollpath.md) cases. No guest result
or receipt is included here.

## Common path

1. The loop releases the kernel lock, services outstanding work and picks
   a thread. The task lock protects the CPU pin. Activation checks the
   lease, owner, cached top and canaries. The shared capture consumes the
   epoch and stages one private register image for the backend invocation.
2. `enter_unlocked` keeps the CPU, pinned slot, view and identity together
   for the invocation. Each entry advertises its own translation window
   and enters RCU. The owner publishes odd and even generations with
   stores, retains the entry fence and increments its own counter. The
   timer and return-work operations reuse the CPU index. Posts still
   compete with user entry through the same atomic word on SMP.
3. x86_64 rechecks the root, executable translation, TLS, flags and SP.
   It selects the PCID and restores registers for IRETQ. SYSCALL switches
   GS and stacks before touching memory through RSP. It saves the integer
   registers directly to the active backend frame, including PC from RCX
   and flags from R11. Only RAX needs a temporary stack slot. The former
   synthetic exception frame and second register copy disappear. RCU
   resumes before kernel service. Vectors with error codes, IRQs and
   fatal IST entries retain their own frame paths.
4. After closing the window, the immediate path matches the operation
   and reads just its register arguments. The CPU slot, running owner,
   native state, lease, epoch, capture address, top and both live 32-byte
   canary edges still have to agree. Only the expected pattern is cached.
   Forced locking, unsuitable traps and private architecture observation
   failures keep their normal boundaries. The first eligible I/O checks
   for a sole caller and existing continuations. Installing a continuation
   or creating a sibling ends this backend invocation.
5. Each admission uses one clock sample. The first checks service sources
   and deadlines. Later posts veto the turn. The 2 ms granule, earlier
   deadlines, 256-entry limit, backward clock rejection and 32 stalled
   samples remain. An immediate result updates the private frame and
   owner-written counters. The final trap goes through the shared
   restart and VFS observers. A committed transfer with a post publishes
   its result once. Ordinary blocking, recovery and dispatch still detach
   the hardware view. The next pick follows `put_prev`.
6. User and system accounting still bracket the backend invocation.
   Under the sequence counter, only the old mode's elapsed total and
   timestamp are written. The clock is sampled inside the transition.
   Reusing an earlier admission sample here would exclude intervening
   time. Kernel copy windows keep depth in the owner CPU record. The
   x86_64 one-byte, one-word and two-word moves read before storing and
   retain the permission checks and cross-page path.

## Work by call

| Path | Work removed and remaining boundary |
| --- | --- |
| getpid | Uses the pinned PID. No argument snapshot, service dispatch or second pick on admission. The clock, work word, live stack checks, translation validation and register exchange remain per entry. |
| Monotonic clock | Reads two arguments. The budget sample supplies the timespec. Width, byte order, mapping and writable output remain checked. Recovery takes the captured path. |
| Private futex | Hashes PID and virtual address directly with the same function as the waiter. A budget refusal no longer probes the bucket twice. Empty WAKE still linearizes under the bucket lock. A collision or waiter goes to normal key comparison. Shared frame keys keep their full digest and pin rules. |
| Signal mask | Reads four register words under a nonblocking signal hold. The staged mask preserves unmaskable signals and checks both masks against pending signals. A failed admission discards the staged input. The terminal dispatch rereads it. A crossed page, fault or newly eligible signal uses normal dispatch. |
| Pipe and UNIX stream | The pipe lock protects the endpoint counts, bytes, revision, record count and extension-page count. Empty record and page sets skip their scans. The first page still resets on drain. Small plain-pipe I/O uses checked scratch up to 64 bytes. UNIX rights, sender ranges, 4 KiB transfers, SIGPIPE and waits keep the ordinary path. |
| UDP | A bound sender can gather into the service transfer slot for a connected or explicit IPv4 loopback destination. A resident receive checks the output and copies the head under the gate before consuming it. Port and peer selection, errors, executor state, readiness and owed receiver work stay with the service. Autobind, copy recovery, source output and flags take dispatch. |
| TCP | A short write reuses its descriptor lookup. The local established stream must have space or data, no pending error or close and no outstanding table deadline. The transport performs the ring transfer, loopback, ACK and changed-channel delivery. A new deadline or unsettled work posts service. No direct user-to-peer memory access is introduced. |
| Self-signal | On x86_64 the sole running leader spills FP before the signal hold. An eligible self-kill queues SI_USER, saves the successful result and uses the normal handler-frame builder. Return decodes the user frame, checks entry and restores edited registers, mask, FP and alternate stack. Bad frames go to the normal fault path. A committed fatal delivery cannot replay the kill. |
| pread | No file-path change. The common entry, short-copy selection and accounting changes apply. Keep the full-sized copy and storage path in the guest comparison. |

The socket path uses the CPU pin and the sole caller's installed fd as its
lifetime guarantee. It checks the canonical caller, live referenced
description and unique provider, with the service gate held for transport
state. Both the socket and handler paths reject an active wait, a deferred
call or a changed address-space root, slot or generation. The socket path
issues no transferable syscall authority. A miss before commit
returns to [captured network dispatch](NETPATH.md). The benchmark includes
poll between send and receive. That call still uses the readiness lane.

## Lock changes and handoff

- No lock split or new lock rank. The live mask replaces a task-lock
  count for a pinned caller. A local socket uses one files lookup and
  checks the referenced description under `ofd_table`. A sibling, wait or
  callback still needs the captured path. Signal and transport gate
  acquisition follows FP spill where serving is possible.
- Pipe and transport wakes still publish the reverse-index notification
  and wake serial. A release-published bucket claim count allows an
  acquire probe to skip an empty `wait_hash` lock and ticket batch.
  Registration under the condition lock or registration before readiness
  recheck covers a racing wake. Detached claims and collisions are
  conservative. Owner unlink and nonempty detach keep the lock.
- A ready thread wake can name a parked local peer under the existing
  run-queue lock. If the waker parks, the next pick can take that node
  directly within the fair granule. Audio refill wins. Steal and removal
  forget the node. A competing queue gets a normal pick between bypasses.
  Task validation, CPU placement, affinity and stop checks still run.

## Hosted regression checks

The x86_64 model advances time by 250 microseconds per short trap and
500 microseconds per network trap. The last trap crosses the time limit.

- `loop_cost_tests` checks one capture, activation and pick for a quiet
  256-entry getpid turn with 261 clock reads. Eight clock calls use
  14 reads. Eight private wakes use eight bucket holds. Four mask pairs
  have four outputs and nine input reads including the terminal retry.
  Four pipe pairs need no rights scan, page scan or wait-hash hold.
  Four self-signal pairs need one activation and one capture. A corrupt
  CS exercises the refusal and pending exit.
- Two sends and two receives use one validation and one frame comparison
  in bounded mode, four of each in single mode. With two sockets and an
  epoll watch the bounded UDP and TCP cases take 43 and 46 debug lock
  acquisitions. With 128 sockets they take 41 and 40. Separate rounds
  exercise explicit sendto or write, poll, recvfrom and a terminal
  getpid. They verify the payload and reported readiness. Socket admission
  cases reject a stale generation, active wait, flags and a copy callback
  before reading the payload.
- `kernel_work_tests` checks counter writes and nested windows.
  `run_queue_tests` covers parking, competition and lag. `wait_hash_tests`
  checks collisions, detached claims and registration races.
  `native_futex_bucket_tests` covers queued waits, requeue and interrupts.
  The RCU source-order check pairs the x86 register slots with their
  restore offsets. The hosted trap test links the assembly and checks
  short overlapping copies and fault classification.

## Integration and remaining work

Exported C++ layout changes are `PipeBuffer::extra_pages`,
`BasicCpuSlot::parked` and 64-byte alignment, the `ActiveRunQueue` peer
pointer and bypass flag, atomic `WaitHash` bucket claims, the
`CpuRecord` walk depth and the cached CPU in `KernelWindow`. Review
containing arrays, `SchedulerState` and `Kernel` on each target even
where a field fits padding. The Linux bridge, return-work and window
helpers also change inline code. No module ABI number, user frame or
wire-format change. Consume matched architecture and mode SDKs.

The other nine stubs retain their trap frames. A direct save there needs
an owned stack and scratch register before clobbering user registers,
the architecture's PC and status normalization, FP ownership and a
matching RCU boundary. Retain O32 stack words, MIPS delay-slot and
private capture checks and PPC condition-register handling. Extending
in-place signal delivery also needs each profile's handler and restore
readiness contract.

Build all ten profiles, boot standalone and check the paired OS SDK.
Measure the full benchmark and per-call profiles in the one-CPU x86_64
release guest. Include forced locking, invalid and crossing pages, FP
and TLS preservation, asynchronous signals, peer exit, empty and full
pipes, descriptor reuse, socket errors, transport timers and blocking
handoffs. Check SMP shootdowns, wake diagnostics and fairness under
contention. Keep qualification receipts in ObfuscationEvidence.
