# Bounded syscall return

The second pass uses the joined one-vCPU x86_64 release run at `e414249c`.
Hosted checks do not measure guest instructions. The module ABI number is
unchanged. `KernelEntryStackAccounting` and `KernelEntryStackPool` gain an
activation counter. `SchedulerState` gains an atomic wait-review word,
affecting the derived scheduler and embedding kernel. The stack state and
observer enums gain values without changing storage. The hardware frame,
CPU slot and user interfaces keep their layouts.

## What crosses a trap

The [scheduler](../modules/scheduler.md#bounded-return) supports a bounded
turn on every admitted CPU. Public single steps and forced-lock dispatch
retain the single-trap contract. Every profile shares the same admission.

* Native and Linux identity reads can complete on the backend's private
  frame. The hardware must report a syscall at a valid
  privileged SP in the active view. The adapter excludes unsuitable traps
  including delay slots. The private MIPS and PPC paths check their hardware
  observations too. The pinned slot supplies the process and thread, which
  must still be running with the same IDs, owner, lease, top and generation.
  A sole caller can reuse identity and lease validation across Linux
  scalar calls in one backend invocation. The capture address, active
  epoch, generation, top and both canary edges remain live checks.
  Monotonic time can use the admission sample for a resident output.
  Private WAKE can return zero when its locked bucket is empty. A private
  untimed WAIT can reject an atomic mismatch on a resident word. A plain
  pipe can transfer up to 64 bytes for a sole thread using resident
  memory. Its normal pipe lock and wake path still apply. Failure before
  transfer returns to dispatch for recovery, waiting or SIGPIPE. After
  commit a post or copy failure settles the result once, even on freeze.
  A resident Linux mask update can complete under a nonblocking signal
  hold when neither mask admits a queued signal.
  [IPC cost](astra-ipccost.md) extends the pinned path to ready local
  Linux socket transfers, one-chunk RAM pread and x86_64 self-handler
  entry and return.
  These paths spill a resident FP bank before taking serving gates.
* The final trap reaches the TCB. The restart and VFS observers share a
  single claim over the frame, CPU pin, lease, epoch, sequence and space.
  The space hold covers both when siblings can replace the mapping.
  Independent claims still verify the complete observation. Only statx
  needs the VFS observer's saved image.
* Ordinary calls detach the hardware view while retaining the activation.
  Dispatch can create restart and wait records. Resuming the same slot
  issues a fresh view epoch. A wait arm, deferred trap, yield, outstanding
  delivery, stop, process replacement, interrupt or fault takes the full
  boundary. [Caught self-signals and validated returns](ASTRA_ENTRY_COST.md)
  can retain a pick across separate activations when dispatched. The
  x86_64 backend can also complete them within one activation.
  No ptrace or seccomp interceptor is enabled.
  Any future interceptor must veto the shortcut before execution.
* A completed captured loopback transfer can rejoin the ordinary return
  after publication under its original description. The dispatcher skips
  a second result write. Forced-lock and deferred dispatch keep their
  original boundary. [Network handoff](NETPATH.md) details the ownership
  checks and the conditions for omitting the network post.
* An occupied turn ends at the first competing eligible thread, work post,
  due deadline, missing or backwards time sample, 2 ms fair granule, 32
  consecutive samples without progress or 256 entries. The scheduler
  charges the whole interval once at `put_prev`.
  Every hardware entry publishes the root, enters and resumes RCU, and
  closes the user window, even on refusal. Immediate returns share a
  backend accounting interval. An ordinary dispatch separates two user
  intervals so the dispatcher itself is charged as system work.
  A shootdown waits for that window. The next attempt revalidates the root
  and executable mapping, TLS, flags and stack on the selected backend.
  Repeats count as calls in entry and identity statistics, with one step
  for the whole turn. They do not open extra overlap measurement scopes.

### Stack ownership

The kernel entry pool on all ten profiles has two mapped supervisor canary
pages per stack. The unmapped guard below the initial **user** stack is
separate. Full scans cover preflight, lease top checks and retirement
before reuse. Activation, deactivation and each inner transition check
the 32 bytes next to each end of the stack. A contiguous overflow crosses
that edge. A skipped edge can delay detection until retirement. Test-point
builds scan both pages on every transition. An inactive epoch lookup validates the
pool, slot, generation, owner, state and quarantine under the lock. It
does not rescan memory. No hardware writer owns that view. A stale handle,
expired epoch, foreign view, wrong CPU or wrong stack top cannot resume.

## Work that ends a turn

Only the owner resets `smp::return_work[cpu]`, before scanning sources.
The first admission checks older work under the relevant gates and samples
the earliest scheduler, storage, kernel timer and network deadlines. Later
admissions take fresh time samples and check the same limits. Producers
publish their state before posting. SMP reset and post use sequentially
consistent exchanges, so coalesced posts carry preceding publications to
the reset. The final sequentially consistent load commits the return.
An earlier post either precedes the reset and its source inspection or
vetoes that load. A later post survives for the next trap. `post` kicks a
sleeping remote owner. `post_before_wake` uses the source's own wake path.
On the seven UP profiles interrupts are masked and publication uses a
release store and compiler fence with an acquire check.

The table names the publication sites and hosted checks. Test names without
a file refer to `tests/host/loop_cost_tests.cpp`.

| Source and publication site | Coverage |
| --- | --- |
| Runnable placement and wake, remote eligible steal, off-CPU publication on put, process and thread affinity, wait arm and earlier heap deadline in `sched/scheduler.cpp` | `queue_posts` creates local and remote owners, arms and completes a wait and changes both masks. `bounds` checks competitors and time limits. |
| Stop, exit, freeze and exec through owner flags in `sched/task_table.hpp`, continue and job work in `sched/job_control.inc` | `queue_posts`, `bounds` and `interrupt_return` exercise stopped, frozen, exiting and continued groups. Pick and owner publication use the same task lock. |
| Shared and directed signals and SIGPIPE in `runtime/signals.cpp`, owed job signals in `runtime/jobctl.cpp`, file stop in `runtime/file_io.hpp` | `late_posts` and `interrupt_return` cover queueing and delivery, including work posted during an entry. |
| TTY outbox append in `sched/terminal.hpp`, seat acquisition in `runtime/display.cpp`, input IRQ device mask in `interrupt/platform_irq.cpp` | `late_posts` exercises four signal types and acquisition. `seat_post` clears the top-half post before invoking the real bottom half with and without an active device. `service_turn` and `display_turn` check service counts. |
| Event bits, timer tick and IRQ top halves in `interrupt/platform_irq.cpp`, republished bottom halves in `interrupt/irq_chip.hpp` | `service_posts` covers each event, tick, edge and both drain races. `irq_wait_time_tests` covers idle and remote wakes. |
| Network updates in `net/service_gate.hpp`, including changes to UDP readiness, send credit and failure | `service_posts` uses local and remote updates. `service_turn` opens and closes a socket. Native and Linux UDP owner models check retained waits. `network_turns` checks settled local transfers over four consecutive calls. |
| File poll registration in `runtime/file_io.hpp`, mapped file work in `runtime/mapped_pages.inc` via `post_drain`, audio drain in `audio/node.cpp` | `service_posts` checks pending, retry and removal. `split_file_io_tests` and `audio_node_tests` exercise the service paths. |
| CPU timer changes in `runtime/timers.cpp`, earlier retry deadlines in `sched/scheduler.cpp`, wall time adjustment in `arch/realtime.cpp` | `service_posts` queues an owed real timer. `linux_timers_tests` checks idle admission, CPU accounting and projected deadlines. `realtime_set_concurrency_tests` checks invalidation and refused updates. |
| Module timer, task readiness and yield in `sched/kernel_tasks.hpp`, RCU period request and callback work in `smp/rcu.hpp` | `task_posts`, `rcu_link_tests` and the concurrent RCU models cover the sources. |
| CPU requests in `smp/hotplug.hpp`, power commit in `core/shutdown_commit.hpp`, admission closure in `runtime/smp.cpp` | `service_posts` submits and abandons a hotplug operation, commits a model shutdown and closes admission. `native_power_dispatch_tests` exercises shutdown paths. |

The injection model posts 42 ways at each of 18 ordinary handoffs and 7
handoffs each for identity and monotonic time. A post before the final load must prevent the next entry.
A post after that load must prevent a third entry. These interleavings check
the decision and persistence of the word. They cannot establish hardware
IPI delivery, weak-memory correctness or CPU hot-unplug behavior.

The empty tty path reads one pending flag before taking the tty lock.
Storage polling needs a registered request. UDP readiness delivery needs
a changed socket, new credit or a failure transition. A receive ticket
selects the thread's lease slot, then validates the object and ticket.
Owner cancellation and socket close or flag changes request targeted
reviews. Deadline and channel completion stay independent of these reviews.
Display polling skips an unchanged inactive seat with no retirement, input or due work. An active
lease retains periodic service for vblank. The post-service clock sample
still drives deadline expiry.

## Architecture boundaries

The kernel flags in `xmake/arch.lua` and the backend assembly determine
where an FP bank may stay resident. General-register C++ alone does not
make it safe across callbacks, arbitrary dispatch, or another thread.
The first entry uses the full exchange because the first admission can
serve work while taking gates. Repeated syscalls within that invocation
can retain a bank. A non-syscall trap spills before its handler. Leaving the
invocation, including a refused re-entry, spills a live bank before capture.

| Profile | FP handling | Translation retention |
| --- | --- | --- |
| i386 | General-register kernel C++, x87/SSE retained on repeats | PAE CR3 switches still flush, no PCID |
| x86_64 | General-register kernel C++, FXSAVE64 bank retained on repeats | Per-CPU PCID when available, normal CR3 flush otherwise |
| aarch64 | General-register kernel C++, Q registers retained, FPCR/FPSR switched | Per-CPU TTBR0 ASID |
| arm32 | The bridge inspects live FPEXC and saves D registers. No general-register-only build guarantee | Translation off in the SVC kernel, keep the last user context |
| rv64 | ABI permits FP, keep FCSR and user bank exchange | Per-hart satp ASID or full fence |
| rv32 | ABI permits FP, keep FCSR and user bank exchange | Probe Sv32 ASID bit 0, use ASID 1 or full fences |
| loongarch64 | Disabling SIMD still permits scalar FP, keep FCSR and bank exchange | Direct kernel mappings, invalidate the last user context on change |
| mips | O32 paired FP registers and FCSR stay eager | Non-global user ASID 1, kernel ASID 0 |
| mips64 | N64 scalar FP and FCSR stay eager | Same ASIDs as O32 |
| ppc | Soft float, SPE upper halves share GPRs, keep SPE save and restore | Book E user TID 1 in slots 3 through 15, restore kernel PID |

SMP tag lookup probes the last slot first with full space-ID and generation
checks. Rollover and shootdown are unchanged. The single-context backends
compare root, slot and generation. A translation change or destruction
revokes the matching context. Edits confined to absent reservations leave
it valid. Device insertion or invalidation can evict a different space's
page and still revokes the cached match. A switch to another
space discards the previous match. Executable synchronization remains,
including the MIPS executable-page walk. The TLB model checks selection and
invalidation decisions. The FP model counts transfers at the C++ boundary.

## Joined baseline and next checks

The caller's `2026-12-29-e414249c-icount-1.md` reports median virtual ns per
operation, approximately instructions in this run. The two traces identify
return and poll costs. The other attributions below follow the code paths.
They need fresh traces to establish the dominant remaining cost.

| Operation | Joined median | Work removed or shared |
| --- | ---: | --- |
| getpid | 2,783 | Per-entry accounting and repeated PC timer preparation inside the backend |
| clock_sys | 10,490 | Observer work for intermediate traps, duplicate sampling, repeated x86_64 leaf lookup |
| futex wake empty | 14,232 | Full dispatch for an empty private bucket, repeated key resolution on fallback |
| futex mismatch | 30,002 | Wait allocation and rollback on a resident mismatch. Matches still compare under the bucket |
| pipe1 round trip | 42,739 | Repeated dispatch, full staging buffers and continuation setup on small plain transfers |
| poll1 / epoll1 | 44,128 / 53,361 | Wait object initialization, publication and teardown on ready results, duplicate descriptor pins |
| open + close | 44,796 | Observer decoding around path resolution and installation, second description-table lookup on close |
| stat | 21,421 | Capture validation and unrelated socket decoding before lookup and metadata encoding |
| pread / pwrite 4 KiB | 83,887 / 59,796 | Byte loops across the user boundary, RAM file staging copies, slice clock on a single chunk |
| signal self | 69,606 | Repeated owner lookup and unrelated syscall decoding. Frame delivery and restore retain the full boundary |
| sigmask pair | 44,051 | Wait and timer probes and generic dispatch on a four-register mask change under the signal gate |

Scalar read and write share the staged and page-bounded copy changes with
positioned I/O. Open and stat still resolve the name and check permissions.
Close still runs locks, job, stream and module retirement. No readiness
cache changes poll results or epoll ordering.

For eight synthetic calls the unlocked loop picks and activates once, with
four kernel lock acquisitions instead of 32. Ordinary calls retain eight
captures. Immediate calls need one. The clock model counted 14 reads for
eight immediate calls including step housekeeping, slot accounting and the
final boundary. Eight ordinary getuid calls used 20. The mask path now
uses 14 for eight resident updates. Ordinary
dispatch needs separate user-to-system and system-to-user timestamps.
Admission reuses these samples to check the slice, including time consumed
by dispatch. CPU time readers still sample inside their sequence checks.

## Third pass on ordinary calls

The supplied x86_64 profiles at `f53fc140` are the baseline. Each Linux
profile has a constant syscall table. A row holds the first generated
operation and the overlapping socket, batch, desktop, credential and
restart classifications. It preserves aliases, MIPS bases and the sparse
ARM TLS call. Immediate calls look up the operation. The final trap shares
its classification across capture, routing and dispatch. A resumed frame or a direct model entry
without that row classifies its own number. The descriptor, subcall and
user arguments still determine the actual provider.

| Work omitted on the short path | Invariant and remaining check |
| --- | --- |
| Repeating the process and thread searches during staging | The occupied CPU slot must name both canonical pointers and both IDs. The prepared records must match the lease and image. Entry and return check the slot. Retirement, changed ownership or a changed lease still fails. |
| Five full active-epoch lookups | The observers and backend use the same pool. One lookup validates the active lease and owner. Only the pinned CPU can retire it. The returned view must still be valid for that epoch, and the backend checks the privileged SP. The outer step repeats the SP range check in debug and at test points. |
| Copying and comparing the published frame for a joint claim | The backend keeps a private execution frame across possible retirement. After publication the CPU owns the frame, siblings cannot replace the space under the hold, and no callback separates validation from claiming both observer bits. Independent claims and legacy socketcall argument recovery keep a saved frame and full validation. Debug and test-point builds also take the checked path. |
| Saving unusable restart and VFS images | Only admitted operations can restart. A valid executable site and instruction are required before saving the original frame. Rewinding it belongs to restart. Only statx can enter the deferred VFS executor. |
| Register-file snapshots for scalar results and register arguments | The bridge reads only the selected argument slots. O32 still checks and copies stacked words. Returns update the result slot, MIPS error register or PPC condition bit as applicable. Stat validation finishes before the first output store and padding is cleared. |
| Probing unrelated signal, socket and credential handlers | The profile row excludes those families. Signal waits and timers retain their gates. Unknown numbers keep the unsupported route. |
| Repeated CPU selection and unused free-call accounting slots | A live turn stays on its CPU. The repeat path and free-call scope take the caller's CPU. Freestanding x86_64 can reuse its stable GS index within a function. A free scope samples only configured scheduler slots, still checking available peers at entry and exit. |
| Publishing a one-fd poll owner | A sole thread with no pending owner can poll an anonymous pipe at zero timeout using resident memory and the normal pipe readiness rules. The only output is revents. Other calls retain ordinary pin, recovery and wait handling. |

The clock codec validates the complete timespec before storing its two
target-width words, including for unaligned outputs. The PC timer uses
the backend's CPU and timer record throughout preparation.

Exported layout changes include `FreeSyscallScope`'s CPU bound,
`EpollRegistration`, `EpollObject::Page`, `EpollObject`, `DesktopObjects`,
`EpollCursor` and `EpollSnapshot`. The pipe watch heads and desktop state
change `SchedulerState`, its derived scheduler and the embedding kernel.
`EpollTicket` and `ClassifiedCall<P>` are new types. The owned
`BackendCapture::Observation` names the owning template specialization.
The borrowed specialization is internal to joint capture. The hardware
frame, user records and module ABI number are unchanged.

The [epoll close fix](../modules/desktop-abi.md#epoll_wait) uses
non-owning delivery tickets. The instance generation distinguishes a
reused nested set, even when its first registration gets the same slot
and order. This changes `EpollTicket`, `EpollSnapshot` and `EpollCursor`
and introduces `PollSource`. Only the outer instance needs a wait pin.

For [epoll](../modules/desktop-abi.md#publication-and-wake-ordering),
the lock-debug model drives eight traps per row. Each of 16, 64 and 1024
distinct registration keys on a shared pipe gave the same totals. The
ready case replaces one key with a writable end. These counts include
step housekeeping and measure work, not guest cycles or instructions.

| Eight calls | Picks | Kernel lock acquisitions | OFD table acquisitions | Captures | Target visits | Page pool acquisitions |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| poll, one idle pipe | 1 | 4 | 12 | 1 | 8 | 0 |
| epoll, all idle | 1 | 12 | 24 | 8 | 0 | 0 |
| epoll, one ready | 1 | 12 | 48 | 8 | 8 | 0 |

The flat profiles attribute large infrequent copies to
`runtime_detail::copy_bytes`. The rounded costs times the trap counts
give about 223,300 instructions in each of poll1 and epoll16 despite 211
versus 163 traps, and 202,800 in stat. The difference is consistent with
one 4 KiB page at five instructions per byte. Its direct callers are loader, mapped file
and VM paths. The aggregate has no caller stacks or byte counts. Trace
return addresses and sizes in the guest before attributing that sample
to a particular object. The frame and stat copies removed here have
separate call sites.

Measure the same one-CPU release guest with icount. The goals in
instructions per operation are below 1,200 for getpid and clock_gettime
as a syscall, 4,000 for poll1, 5,000 for epoll16 and the byte pipe round
trip, and 9,000 for stat. Record pread4K too. Vary the number of distinct
idle pipes, include scan sources separately and trace the two pipe halves.

Build and boot all ten profiles, then run native and Linux ABI smoke tests,
FP/TLS pattern changes across alternating calls, faults, signals and other
threads, stale mapping and permission tests, ASID reuse and no-tag fallbacks.
On SMP race remote wakes, migration, cancellation, signal delivery, job
stops, exec, exit, shootdowns, RCU, CPU offline and shutdown. Repeat the
one-CPU benchmark and trace, including a competing runnable thread. Check
the forced-lock build and debug full-lane corruption cases separately.
