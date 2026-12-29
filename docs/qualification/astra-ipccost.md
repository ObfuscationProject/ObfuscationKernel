# Astra 4 syscall and IPC cost

## Measurement boundary

The caller measured whole benchmark operations in a one-CPU x86_64
release guest. The middle column is the starting point for the second
pass. No guest measurement of the working tree is available yet.

| Operation | Before IPC work | At f686f659 | Linux 6.13 | Next guest target |
| --- | ---: | ---: | ---: | ---: |
| getpid | 1,270 | 1,225 | 342 | < 800 |
| clock_gettime syscall | 1,560 | 1,459 | 466 | < 900 |
| Empty private futex wake | 1,393 | 1,233 | 546 | < 850 |
| Block and restore signal mask | 3,418 | 3,202 | 832 | < 1,700 |
| One-byte pipe write and read | 7,334 | 4,229 | 2,283 | < 4,000 |
| UDP 64 bytes | 30,677 | 8,150 | 10,644 | < 16,000 |
| TCP 64 bytes | 37,275 | 11,670 | 19,182 | < 25,000 |
| Self-signal and handler return | 16,214 | 9,737 | 4,395 | < 8,000 |
| UNIX stream 4 KiB | 23,556 | 20,932 | 18,084 | control |
| pread 4 KiB | 10,891 | 10,766 | 5,379 | < 9,000 |
| stat | 8,648 | 8,769 | | recover |
| open and close | 12,615 | 12,812 | | recover |

Check all cases against the 1% regression ceiling, including the
[readiness and file lifetime](astra-pollpath.md) cases. Compare stat and
open/close with the original baseline as well as the immediate parent.

## Release code inspection

The caller's function trace assigns about 290 instructions per getpid
to the immediate dispatcher and 254 to hardware entry. For comparison,
compile the kernel translation units separately with x86_64-elf GCC
14.2.0, the release options in xmake.lua and xmake/arch.lua and the
following effective C++ flags. Inspect the resulting relocatable objects
with `x86_64-elf-objdump -drC --no-show-raw-insn -Mintel`.

```
-std=c++23 -O2 -DNDEBUG -Iinclude -mgeneral-regs-only -mno-red-zone
-DOK_ARCH_TARGET_X86_64 -DOK_ARCH_SMP_START -DOK_GPR_ENTRY
-DOK_KERNEL_FREESTANDING -DOK_NATIVE_SIGNAL_RUNTIME
-DOK_DISABLE_RESCUE_APPS -DOK_NATIVE_COW_FORK
-ffreestanding -fno-exceptions -fno-stack-protector
-fno-use-cxa-atexit -fno-threadsafe-statics -frtti
-Wall -Wextra -Wduplicated-cond -Wpedantic
```

Follow the successful back edge of `enter_unlocked` in runtime/smp.cpp.
Use a later Linux getpid on CPU 0, a sole caller, an already armed timer,
routed interrupts, first table chunk, untagged CR3, valid nonzero FS,
zero GS, unchanged code generation, resident FP, no pending work,
advancing time and a successful first clock-floor CAS. Take the same
branches in both builds. Count each executed instruction once, following
direct jumps, counting calls in the caller and adding the selected
callees separately. The table excludes first and terminal entries.

| Selected code on that path | f686f659 | Working tree |
| --- | ---: | ---: |
| runtime/entry.cpp, repeat body | 290 | 179 |
| Four edge comparisons outside the body | 44 | included |
| Four owner counter helpers outside the body | 16 | included |
| ReturnBudget admission outside the body | 72 | included |
| x86_64/execution.cpp, enter_batched wrapper | 93 | included |
| enter_impl or enter_pinned | 253 | 210 |
| runtime/smp.cpp, loop including back edge | 66 | 64 |
| arch/clock.cpp and accounting callback | 50 + 16 + 11 | 51 |
| **Selected subtotal** | **911** | **504** |

Counting explicit memory operands, GS reads and register saves/restores
gave 285 reads and 126 writes before, 161 and 59 after. Count a
read-modify-write in both columns and omit implicit call and return
stack traffic. The two work-word exchanges, window fence, clock floor
CAS and two TSC fences remain in both walks.

The same walk counted 161 versus 87 explicit compares/tests, 169 versus
97 jumps including unconditional ones and 21 versus 8 calls. Instructions
using RBP or RSP addressing plus explicit pushes and pops went from 179
to 71. That last count includes address calculations. It measures stack
traffic indirectly. The dispatcher reserves 0x28 bytes after register
saves, down from 0x128. Hardware entry reserves 0x48, down from 0xf8. It no longer passes the stack handle and owner
through a large general I/O frame on each scalar call. The cold dispatcher
still holds the I/O temporaries. The slow timer programming arm is separate.

The unmodified assembly costs another 41 instructions to IRETQ, 44 from
SYSCALL to the kernel resume label, 10 at that label and 16 in the syscall
trap handler. The RCU check, enter and resume bodies contribute 12, 27
and 16. CPU-index leaves, IRQ routing and shutdown queries, program code,
first admission, final capture, scheduling and incidental traps also cost
instructions. The subtotal cannot predict a whole guest operation.
Register allocation, block layout and helper outlining change with GCC
and options. An automated branch-address threshold would bind the test
to one object build. Hosted checks instead count the work at its source.

### Other paths

* In the same build the steady clock dispatcher takes 187 instructions,
  plus 17 to encode and call the output helper and 145 in the one-page
  pair write. Empty WAKE takes 184 in the dispatcher plus the bucket
  operation. The empty head is definitive only while the bucket
  lock is held.
* Mask changes take 143 in the dispatcher per trap. For empty queues the
  mask helper takes 158 for block with old-mask output and 143 for restore.
  These exclude the clock callback, signal gate and copies. The eight-byte
  input and output paths take 141 and 143 instructions respectively,
  including the window protocol. The benchmark makes two syscalls and
  three copies. This remains an important guest check.
* The earlier stat and open/close measurements regressed by 121 and 197
  instructions. The supplied stat trace includes about 239 instructions
  per pathname copy and 630 in resolution. A path call enters the backend
  afresh on each capture. It pays for context construction and for rejecting
  the I/O dispatcher. Comparing 0173cb33 to f686f659, the wrapper for a
  first trap with a retained timer grew from 204 to 211 instructions,
  and the one-page 256-byte input and 144-byte output each gained four
  instructions in the short-width selection and wrapper. The immediate
  rejection itself fell from 106 to 100. These deltas explain only part
  of the regression. There is no paired before trace to assign the rest.
* The working tree rejects openat and newfstatat in 63 instructions
  before setting up I/O. First entry and terminal bounds checks now
  appear inside the unlocked wrapper, which takes 255 on this path.
  Including hardware entry and the old batched wrapper gives 557 before
  and 465 after, excluding called services in both cases. The string
  helper scans copied path words for zero bytes and appends a span in
  one move. It never scans past the checked chunk or
  speculatively touches another user page. The 256-byte input goes
  from 123 + 72 to 168 and the 144-byte output from 122 + 74 to 171,
  counting REP as one instruction for this static comparison. Range
  preflight no longer looks up the slot for each leaf. Path components,
  directory permissions, mount traversal, symlinks, metadata and result
  validation still go through the ordinary VFS and POSIX calls.
  Include both the close leg and the final captured call in guest timing.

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
   canary edges still have to agree. The expected pattern is cached per lease.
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

### Checks and their lifetime

* The shared capture starts with the task pin, native-running state,
  pending-syscall check, lease, CPU and view. The first immediate call
  also matches PID, TID, owner, live thread slot and lease against those
  records. Only that caller can create a sibling once it is alone. A
  scalar call cannot switch users, install a continuation, change
  personality, detach the lease or replace the frame. The private
  `checked_owner` flag expires before other operations and at backend
  exit. Shared callers, test-point builds and the private MIPS and PPC
  observation paths keep the full proof. The flag never caches a user
  address, a translation, a signal decision or a clock reading.
* Every turn checks the trap form, fresh syscall number and policy,
  kernel SP, active state, generation, epoch, top and eight edge words.
  This excludes exceptions, stale views, stack escape and contiguous
  overwrite. Only the pinned owner can change the normally aligned
  bounds. x86_64 computes the top at first entry. A continuing trap
  passes the live checks above and a terminal capture gets the backend
  bounds check before publication. The CPU's trap record is borrowed
  only until the next entry. The wrapper returns a value to both
  observers and spills resident FP on refusal. The standalone backend
  entry points keep their original value and error contracts.
* Each x86_64 entry checks initialization, reentrancy, root, slot,
  generation on both sides of the slot reads, use and retirement.
  The first chunk needs no division. Further chunks have the same
  publication rules. The window protects table lifetime. The live PC
  lookup checks user and execute permissions, SP and TLS stay in the
  user window and flags are masked. The stack need not have a present
  page until accessed. CR3 restore, PCID invalidation, FS and GS
  handling, interrupt masking, FP ownership, code synchronization,
  SWAPGS and IRETQ remain. Only tagged CR3 selection needs the TLB tag.
  The same CPU handles code publication before any module can run.
* The odd generation and fence publish entry before validation to
  translation writers. The even generation follows kernel CR3 restore.
  RCU checks exclude readers and nested entry. The transition, trap
  resume and refusal cleanup remain per turn. Work-word exchanges race
  posters and the shared clock floor races readers on other CPUs.
  Removing either atomic protocol would lose ordering. Only owner
  counters use inlined relaxed loads and stores. The original sample
  conversion, invalidation and failure handling feed the scalar
  accounting callback. Zero still refuses admission.
* Runtime failure, shutdown, closed steps, stops and pending work are
  live vetoes. IRQs and faults end the loop. CPU 0 checks pre-existing
  work and service deadlines once, then relies on producer posts.
  Secondaries still check peers, IRQs, signals and stopping each time.
  The uncontended timer path requires a live matching target and limit
  and a clear work word. Later scheduling changes invalidate admission.
  The deadline is clipped to the fair granule by subtraction before
  addition, so it cannot wrap. The backend checks the entry limit before
  routing. The outer dispatch checks it independently.
* One x86_64 kernel window covers the slot and leaf reads of a copy.
  For up to one page of data, including short values up to 64 bytes,
  at most two leaves supply both permission and physical address.
  Check the second leaf before the first store. Missing, supervisor-only,
  out-of-window or write-withheld pages fail. Larger copies still
  preflight the entire range and recheck each leaf when moving data.
  Mask and clock transfers use fixed widths and a boolean result.
  Recovery remains outside the window. A mask output spanning pages
  still goes to dispatch for portability and aliased-input safety.
* A mask change under the signal gate reads the two canonical queue
  slots. Both old and proposed masks must keep queued signals blocked.
  Self-delivery reuses the pinned recipient and gated action and
  directed queue through enqueue and dequeue. The handler still checks
  disposition, restrictions on PID 1, mask, alternate stack, executable
  PC and writable SP. The x86_64 codec fills a fresh image directly,
  unrolls register order and scrubs FP padding. Sigreturn still stages
  user bytes, validates selectors, flags, bounds, MXCSR and xstate and
  admits the destination before changing the live frame.

## Work by call

| Path | Work removed and remaining boundary |
| --- | --- |
| getpid | Uses the pinned PID. No argument snapshot, service dispatch or second pick on admission. The clock, work word, live stack checks, translation validation and register exchange remain per entry. |
| Monotonic clock | Reads two arguments. The budget sample supplies the timespec. Width, byte order, mapping and writable output remain checked. Recovery takes the captured path. |
| Private futex | Hashes PID and virtual address directly with the same function as the waiter. A budget refusal no longer probes the bucket twice. Empty WAKE still linearizes under the bucket lock. A collision or waiter goes to normal key comparison. Shared frame keys keep their full digest and pin rules. |
| Signal mask | Reads four register words under a nonblocking signal hold. The staged mask preserves unmaskable signals and checks both masks against pending signals. A failed admission discards the staged input. The terminal dispatch rereads it. A cross-page output, fault or newly eligible signal uses normal dispatch. |
| Pipe and UNIX stream | The pipe lock protects the endpoint counts, bytes, revision, record count and extension-page count. Empty record and page sets skip their scans. The first page still resets on drain. Small plain-pipe I/O uses checked scratch up to 64 bytes. UNIX rights, sender ranges, 4 KiB transfers, SIGPIPE and waits keep the ordinary path. |
| UDP | A bound sender can gather into the service transfer slot for a connected or explicit IPv4 loopback destination. A resident receive checks the output and copies the head under the gate before consuming it. Port and peer selection, errors, executor state, readiness and owed receiver work stay with the service. Autobind, copy recovery, source output and flags take dispatch. |
| TCP | A short write reuses its descriptor lookup. The local established stream must have space or data, no pending error or close and no outstanding table deadline. The transport performs the ring transfer, loopback, ACK and changed-channel delivery. A new deadline or unsettled work posts service. No direct user-to-peer memory access is introduced. |
| Self-signal | On x86_64 the sole running leader spills FP before the signal hold. An eligible self-kill queues SI_USER, saves the successful result and uses the normal handler-frame builder. Return decodes the user frame, checks entry and restores edited registers, mask, FP and alternate stack. Bad frames go to the normal fault path. A committed fatal delivery cannot replay the kill. |
| pread | A sole Linux caller can read one chunk up to a page from a RAM node. The installed fd holds the description. The ordinary Linux positioned decoder, POSIX pread, access notifications, checked buffer and copy still run. No position or writer claim is needed. A post or error after the transfer settles once. Shared files, devices, providers that may park, stack arguments and larger requests retain captured dispatch. |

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
- A synchronous RAM pread still publishes the request and takes the
  file request lock for admission and removal. Group stop sees the owner
  and exec drain bars admission. The borrowed descriptor avoids the
  extra retain and release under the description lock. There is no new
  lock, rank, global cache or handoff rule in the second pass.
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
- Eight quiet Linux identity, clock, mask and empty-wake calls reach
  seven scalar checks after the first proof, including the time-limit
  refusal. Eight 4 KiB RAM reads use seven synchronous completions and
  one terminal capture, 15 clock reads and eight outputs. The model
  checks both data ends and request cleanup. Eight stat calls use eight
  captures and four open/close pairs use five. Both verify early path
  routing and word scanning. Four self-signals reuse four gated recipients.
  The x86_64 table model exercises widths 1, 8, 16, 63, 64 and 4096,
  including a bad second leaf and an unchanged destination on refusal.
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

This follow-up makes no further exported layout or module ABI number
change. The flag in `RepeatContext` and the x86_64 `EntryFp` state
are private. The clock callback and inline helpers change code only.

The first pass's exported C++ layout changes are `PipeBuffer::extra_pages`,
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
