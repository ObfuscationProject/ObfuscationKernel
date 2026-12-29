# Bounded syscall return

This is a design and cost model for the kernel loop. The baseline is the
one-vCPU x86_64 release icount run at `968292c4`. No guest result for the
changed kernel is implied. Module ABI 106 and UAPI 0.23.0 are unchanged.
There are no exported layout changes. The new FP argument belongs to private
assembly entry points. Neither the user frame nor the CPU slot gained a field.

## What crosses a trap

The [scheduler](../modules/scheduler.md#bounded-return-on-cpu-0) already
supports a bounded CPU 0 turn. Only the unlocked kernel loop uses it.
Public single steps, forced-lock dispatch and secondary CPUs retain the
single-trap contract. Every profile shares the same admission code.

* A successful native or Linux `getpid` or `gettid` can complete on the
  backend's private frame. The hardware must report a syscall at a valid
  privileged SP in the active view. The adapter excludes unsuitable traps
  including delay slots. The private MIPS and PPC paths check their hardware
  observations too. The pinned slot supplies the process and thread, which
  must still be running with the same IDs, owner, lease, top and generation.
  Neither identity call can block, change user memory or need restart state.
  Only the final trap is copied back and claimed by the restart and VFS
  observers. Both claims still compare every register and FP byte, in blocks
  of eight machine words. Failed admission leaves the syscall for dispatch.
* Ordinary completed calls can keep the pick but need their own lease
  activation and capture. A wait arm, deferred trap, yield, signal operation,
  process replacement, interrupt or fault takes the ordinary boundary.
  Cancellation, stops, exit, exec, deferred delivery and retirement remain
  with their owners there. There is no enabled ptrace or seccomp interceptor
  in this path. Adding one requires gating the identity shortcut before
  reading or encoding a result.
* An occupied turn ends at the first competing eligible thread, work post,
  due deadline, missing or backwards time sample, 2 ms fair granule or 32
  entries. The scheduler charges the whole interval once at `put_prev`.
  Every hardware entry still brackets actual user time, publishes the root,
  enters and resumes RCU, and closes the user window, even on refusal.
  A shootdown waits for that window. The next attempt revalidates the root
  and executable mapping, TLS, flags and stack on the selected backend.
  Repeats count as calls in entry and identity statistics, with one step
  for the whole turn. They do not open extra overlap measurement scopes.

### Stack ownership

The kernel entry pool on all ten profiles has two mapped supervisor canary
pages per stack. The unmapped guard below the initial **user** stack is
separate. Ordinary release transitions check four 64-bit words at the inner
edge of each lane. Contiguous stack growth must cross that edge to reach
the rest. A discontinuous write can skip the sample. Both full lanes are
checked on first activation, CPU handoff, inactive preflight, retirement
(including exit) and reuse, and at every transition in debug builds. A
repeat joins exit and entry at one check by the pinned active owner. A bad
edge returns through deactivation and quarantine. A stale handle, copied
view from another epoch, wrong CPU, owner or top cannot authorize a repeat.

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
| Network updates in `net/service_gate.hpp`, including changes to UDP readiness, send credit and failure | `service_posts` uses local and remote updates. `service_turn` opens and closes a socket. Native and Linux UDP owner models check retained waits. |
| File poll registration in `runtime/file_io.hpp`, mapped file work in `runtime/mapped_pages.inc` via `post_drain`, audio drain in `audio/node.cpp` | `service_posts` checks pending, retry and removal. `split_file_io_tests` and `audio_node_tests` exercise the service paths. |
| Timer reviews with no heap key in `runtime/timers.cpp`, wall time adjustment in `arch/realtime.cpp` | `service_posts` queues an owed real timer. `realtime_set_concurrency_tests` checks invalidation and refused updates. |
| Module timer, task readiness and yield in `sched/kernel_tasks.hpp`, RCU period request and callback work in `smp/rcu.hpp` | `task_posts`, `rcu_link_tests` and the concurrent RCU models cover the sources. |
| CPU requests in `smp/hotplug.hpp`, power commit in `core/shutdown_commit.hpp`, admission closure in `runtime/smp.cpp` | `service_posts` submits and abandons a hotplug operation, commits a model shutdown and closes admission. `native_power_dispatch_tests` exercises shutdown paths. |

The injection model posts 42 ways at each of 18 ordinary handoffs and 7
identity handoffs. A post before the final load must prevent the next entry.
A post after that load must prevent a third entry. These interleavings check
the decision and persistence of the word. They cannot establish hardware
IPI delivery, weak-memory correctness or CPU hot-unplug behavior.

The empty tty path reads one pending flag before taking the tty lock.
Storage polling needs a registered request. UDP readiness delivery needs
a changed socket, new credit or a failure transition. Live receive owners
still require cancellation and descriptor checks. Display polling skips an
unchanged inactive seat with no retirement, input or due work. An active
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
compare root, slot and generation and revoke the match on remap, directory
change, device insertion or invalidation and destruction. A switch to another
space discards the previous match. Executable synchronization remains,
including the MIPS executable-page walk. The TLB model checks selection and
invalidation decisions. The FP model counts transfers at the C++ boundary.

## Cost projections

The caller's `2026-12-29-968292c4-icount-1.md` gives median virtual ns per
operation, approximately instructions at this icount setting. Only the
baseline column is measured. The estimates are ranges for the same
single-CPU release workload. They assume no active display lease and no
persistent work. They are especially sensitive to scheduling in paired tests.

| Operation | Measured before | Estimated after |
| --- | ---: | ---: |
| getpid | 30,924 | 1,800–2,200 |
| gettid | 31,179 | 1,800–2,200 |
| getpid_pair, per call | 39,502 | 4,000–23,000 |
| clock | 33,903 | 13,000–18,000 |
| clock_sys | 33,907 | 13,000–18,000 |
| yield | 40,377 | 22,000–26,000 |
| futex_mismatch | 35,438 | 17,000–21,000 |
| futex_wake_empty | 30,795 | 13,000–17,000 |
| futex_roundtrip | 82,234 | 45,000–55,000 if two wake traps dominate |

The old trace includes a timer interruption. Its entry, trap, accounting
and RCU portions around the first call total about 1,220 instructions.
Allow 250–450 more for identity, ownership, time, work and result handling,
plus 10,000–16,000 once per full turn. The two 4 KiB lane scans on each
side formerly cost about 15,000 instructions per trip. Expect about
100–230 for two edge checks or 60–120 for the joined check, with 16 or 8
64-bit loads instead of 2,048. Full capture comparisons cost about 3,100
instructions before, an estimated 700–1,600 at the boundary and zero on
intermediate returns. The other rows chiefly subtract these common costs.
Paired calls can force a pick on every trap. A futex wait or retry changes
the number of traps per exchange.

In the eight-call hosted identity model, single steps versus a bounded turn
take 8 versus 1 picks, activations and captures, 32 versus 4 kernel lock
acquisitions, 48 versus 28 clock reads, and 8 versus 2 FP load/spill pairs.
Eight clock reads still take eight captures, with 1 pick and 36 clock samples
instead of 8 picks and 56 samples. These counts do not establish the
2,000-instruction target. Recheck root validation and switches, TLS MSRs,
per-entry accounting, RCU and the full boundary at least once per 32 calls
in the next trace.

Build and boot all ten profiles, then run native and Linux ABI smoke tests,
FP/TLS pattern changes across alternating calls, faults, signals and other
threads, stale mapping and permission tests, ASID reuse and no-tag fallbacks.
On SMP race remote wakes, migration, cancellation, signal delivery, job
stops, exec, exit, shootdowns, RCU, CPU offline and shutdown. Repeat the
one-CPU benchmark and trace, including a competing runnable thread. Check
the forced-lock build and debug full-lane corruption cases separately.
