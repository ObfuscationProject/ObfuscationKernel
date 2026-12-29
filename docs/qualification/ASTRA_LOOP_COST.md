# CPU 0 between native entries

The [bounded return](SYSCALL_RETURN.md) now keeps the activation for
ordinary completed calls on every admitted CPU. Immediate calls can also
retain the hardware view and backend frame. The line audit below
describes the original path.

## Before the change

Line numbers refer to a22833b58e7a5808e45a9c7a2ab978fa9718f8c9.
Follow the normal unlocked build from a syscall handler's return. E denotes
`src/user/runtime/entry.cpp`, S `src/sched/scheduler.cpp`, M
`src/core/kernel_main.cpp`, P `src/user/runtime/smp.cpp`. A pass means
one trip through the outer loop. A tick is the normal 10 ms service interval.
An interrupt, fault, blocked call or yield can end a turn much sooner.

| Site | Action and purpose | Required frequency |
| --- | --- | --- |
| E3910–3958 | Finish free scope, consume retry and owed SIGPIPE, change gate order for locked retry, check freeze, count route and named call | Each applicable dispatch, before publishing a result |
| E4199–4242 | Leave network then signal gate, recover canonical records after locked dispatch, commit MIPS64/PPC clone relocation | Each held gate, potentially replacing call or clone respectively |
| E4243–4266 | Retain file slice, bind incomplete descriptor waits or clear pending and console epoch and encode result, handle failure, unbind and unpin | Each dispatch as applicable, including a direct return |
| E4267–4271 | Settle a requested file stop | When posted, before resuming |
| E4272,2214–2285 | Snapshot wait under task lock, classify deferred/interruptible park, handle pending signal or probe | On parking, never for an ordinary completed call with no wait |
| E3364,4273, src/posix/posix.cpp 239–242, S2530–2539, include/ok/sched/scheduler.hpp 1956–1962 | activate(0) routes to put_prev | Only when yielding ownership |
| S1650–1711 | Clear slot, sample clock under task lock, fold process/thread/CPU time, debit lag, enqueue or start sleep credit, publish off CPU, unpin, notify idle destination | At turn end, never between uninterrupted entries of the same owner |
| E4274–4288, step_lock.hpp 35–38,94–102, E126–137 | Count lock-free step, detect shutdown or failure, unwind lock, service file slice IRQs, flush diagnostics, clear active flag | Once per step, quit early on failure, shutdown or slice |
| P478–483, src/core/entry.cpp 535–538 | Reacquire serving device lines and mark BKL work, return to caller | Only on returning to locked loop |
| M164,85–117 | Advance shutdown after syscall, report failure or interrupts and take final power action | Posted request and subsequent shutdown passes |
| M165–184 | Serve one hotplug request, optional debug cycle, check fatal runtime status | Pending request, debug pass or failure |
| M185–217 | Combine task progress and pending state, consume console/input bits, poll one byte/key, deliver to tty or GUI | Posted or polling source, pending work before sleeping |
| M218–231 | Pace rescue UI every 2048 passes, mark BKL work | Pass count, never needed per syscall |
| M232–247, E3225–3232 | Recheck events and hotplug, drop BKL, test idle flag and own queue, wait if idle, otherwise RCU idle/poll/resume, retake BKL serving lines | Sleep handshake only for idle. Even a busy CPU ran the fallback poll when did_work was false |
| M248–253 | Pace GUI on non-native idle | Never for native execution |
| M124,85–117 | Advance shutdown before service | As above, including requests while waiting |
| M125–139 | Drop BKL in unlocked native build, drain platform bottom halves | Pending line after IRQ or remote post |
| M140–154 | Poll link under network gate, read clock, run root storage age hook under provider gate and diagnose failure | Even without posts, bounded periodic service |
| M155–162 | Run module tasks, timers, RCU coordinator and callbacks, reacquire BKL serving lines | Ready work, due timers and periodic progress |
| M163, src/core/entry.cpp 535–538, P466–477 | Enter step wrapper and drop BKL unless forced | Once per pass |
| E3251–3287,115–124 | Clear scheduler idle, check admission/shutdown and reentrancy, publish active then recheck closure, construct StepLock, validate service stack and runtime | On admission. Keep active across retained entries so shutdown still drains them |
| E3288–3309 | Settle caller's leftover slot, check started, read clock or fail | Leftover only on irregular entry. Need a time bound even without interrupts |
| E2053–2083 | Prune pipe waits, test earliest, expire due thread tickets under signal gate, reinsert process keys, take housekeeping turn and signal gate | Due keys and CPU 0 pass. Other CPUs only try when due |
| E2084–2136 | Retry quarantined and shared retirement, report broken affinity, optional fixture, publish POSIX time, prune departed UDP, reap children/orphans and check failures | Retained work or periodic pass. Keep time current for clock users |
| E2137–2168 | Scan UDP, prune PTY/child/poll, service display/input/vblank, expire heap and run process timers | Posted or periodic services, due deadlines before next entry |
| E2169–2211 | Drain tty outbox, job control and deferred signals, settle stops, check failure, queue/signal audit every 256 passes and poll probe every fourth audit | Owed work or periodic pass. Audits count passes |
| E3314–3331 | Re-read earliest, display and private wait hints for idle, release BKL and recheck status | Idle decision and end of sweeps |
| E3332–3354, S1187–1311,1775–1807 | Pick by fair lag, steal if empty, validate sequence, lifecycle, affinity and run flags, occupy and pin, publish on_cpu, record dispatch and clock. On miss publish idle, fence, recheck and retry. Clear idle on success | Scheduling boundary only |
| E3355–3397,3185–3220 | Check slot identity, classify resume, take lock if needed, check freeze, pipe signal and pending exit | Pick, pending continuation or changed group/signal state |
| E3398–3422, S3711–3735,1372–1389 | Audit probed poll, resume interrupted wait, unlink settled channels and mark running | Probe or wait resumption |
| E3423–3475 | Continue captured file request, settle stop, guard UDP ownership | Retained work or stop |
| E3476–3524 | Resolve owned poll/futex/sleep, publish result, restore running after rearm, preserve deferred trap and delay slot | Wait or deferred syscall only |
| E3525–3554 | Clear UNIX connect state, deliver signal when locked, write child TID once, release step lock | Completed continuation, deliverable signal, first child entry or held lock |
| E3555–3600, src/user/native_shared_capture.hpp 27–49 | Verify identity, activate entry stack, establish ABI readiness, sample translation sequence, stage restart and VFS capture, enter backend | Every entry. Retain the CPU slot, never an active entry lease |
| P129–156, S1313–1335 | Check RCU transition, account user start under task lock, publish address space, release caller BKL if held, enter RCU user mode and hardware wrapper | Every entry, including a quiescent pass. P157–169 pairs the resume, space exit, accounting and optional lock on every trap |

Secondary CPUs instead run src/smp/bringup.cpp 783–811 and P424–460.
They check stopping, report RCU, handle test work, drain pending IRQs,
run one step and may wait locally. They do not own CPU 0's services.

The native queue has no per-user priority ordering (S1200–1241 and
`docs/modules/scheduler.md`). A local competitor should force a real
pick even before the 2 ms FIFO granule expires. Reusing the slot must
preserve the existing kernel policy, the real elapsed debit and all
trap-specific dispatch, capture and entry checks.

## Hosted operation counts

Run `python3 -B scripts/test_loop_cost.py`. It builds one x86_64 hosted
model and starts two fresh processes. The control follows the original
loop handoff with the one-trap `step`. The second uses
`step_from_kernel_loop`. Both have the same accounting and publication
hooks. The fixture exercises real native dispatch with synthetic traps,
an occupied entry stack and a stepped clock. A pass counts one handoff
from a locked caller through the step and back. Picks count successful
slot occupations. The lock count includes the fixture's acquisition and
the hosted resume check. The clock handler itself runs unlocked.

| Work | Passes before → after | Picks | Big kernel lock acquisitions | Monotonic reads |
| --- | ---: | ---: | ---: | ---: |
| 8 completed clock_gettime calls | 8 → 1 | 8 → 1 | 32 → 4 | 56 → 14 |
| 8 getpid or gettid calls, either personality | 8 → 1 | 8 → 1 | 32 → 4 | 48 → 14 |
| 8 resident Linux mask changes | 1 bounded | 1 | 4 | 14 |
| 4 x86_64 self-signals with handler and sigreturn | 1 bounded | 1 | 4 | 14 |
| Blocking nanosleep | 1 → 1 | 1 → 1 | 4 → 4 | 7 → 7 |
| Computing thread, timer trap | 1 → 1 | 1 → 1 | 4 → 4 | 6 → 6 |
| Empty queue, idle decision | 1 → 1 | 0 → 0 | 3 → 3 | 3 → 3 |

The eight-entry samples advance time by 250 µs per entry, giving exactly
2 ms in the clock row. Both clock runs produce eight user outputs. Per clock call, picks
fall from 1 to 0.125, acquisitions from 4 to 0.5 and clock reads from
7 to 1.75. Each pass includes the sample after display service that
bounds timer expiry. Immediate repeats use one sample for admission and
any monotonic result. Eight ordinary getuid calls also take one pass and
one activation. They use 20 reads, including both edges of each user
interval for separate system and user accounting. The mask cases use one
capture, including with a blocked pending signal. At 1 µs per entry, 256
Linux getpid calls used one pass, one activation, one capture and 261
clock reads. The [IPC follow-up](astra-ipccost.md) keeps one activation
and one terminal capture for four x86_64 handler and return pairs.
The [entry cost follow-up](ASTRA_ENTRY_COST.md)
describes the longer turn and the stalled-clock bound.
These are selected operation counts. The control shares the split CPU accounting.
The bounded step also resets a work word per pass, checks old work once
and reads the word on each successful repeat. Posters write the word even
when a repeat is impossible.

These counts exclude outer-loop services, hardware entry, IRQ service and
the halt itself. A real idle wait takes two additional timestamps. The
test also covers stopped time, child and module deadlines, a newly posted deadline, waiting
and newly runnable peers, signal delivery, stop, kill, exec freeze, affinity,
events, a top half and a grace-period callback. See the
[return ordering argument](../modules/scheduler.md#publication-and-return-ordering).

## Guest checks still required

Build all profiles, boot the standalone images and consume their exported
SDKs in the paired OS. Repeat the clock and arithmetic measurements on
one and four CPUs, with and without contention. Compare CPU and PID splits
during work, actual idle and hotplug. Check real preemption, IRQs and IPIs,
deadlines, signals, group transitions and shutdown under a syscall flood.
Observe network, root storage, module-task and RCU progress. Repeat idle
and wake tests with remote queue submissions and network updates.
