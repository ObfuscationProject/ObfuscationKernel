# Astra 3 readiness and file lifetime, with batch 4 follow-up

## Measurement boundary

The supplied one-CPU x86_64 release SDK profiles are from
`whole-0fe8ce12`. The benchmark in `tests/linux/bench` polls one counter,
waits for one event among 16 counters and holds a file open across
repeated read-only opens and closes. The profiles report instructions
per trap. Divide a row by its calls per trap to estimate one invocation.
Count both syscalls for an open/close pair.

The caller supplied the batch 4 guest counts before the follow-up repairs.
No guest counts are available for the changes below.

| Operation | Original instructions per operation | Batch 4 | Original guest goal |
| --- | ---: | ---: | ---: |
| poll1 | 7,583 | 2,366 | below 3,000 |
| epoll16 | 8,193 | 2,785 | below 3,000 |
| open_close | 20,466 | 13,067 | below 14,000 |
| stat | 8,900 | 8,900 | |
| getpid | 1,256 | 1,270 | below 1,150 |
| pread4k | 10,853 | 10,853 | regression control |

## Hosted checks

- The loop model counts entries, captures, scheduler picks, provider probes,
  locks and page-pool work. The last trap crosses the return budget.
  Eight calls use one capture and one pick. For 16, 64 and 1024 pipe
  registrations, the idle runs visit zero providers and the one-ready
  runs visit eight. The batch 4 follow-up reduces description-table holds
  from 11 to four for eight eventfd polls, with one files lock acquisition.
  Eight epoll waits take 23 description-table holds. Neither allocates a
  wait object. The model also tests empty, full and drained counters.
- Four open/close pairs with fd 3 held take five captures and no page-pool
  holds. A 256-entry getpid turn uses one capture and 261 clock reads.
- The desktop model checks ready-list membership, timer alias ordering,
  edge and one-shot reports, nested sets, page pressure, edits and reuse.
  The two nested sets with 100 UNIX endpoints need three instance links.
  Descriptor races exercise wake publication and provider lifetimes.
  The window model checks that a quiet file leaves the scan list.
- RAM path metrics check one walk, one credential snapshot, one description
  claim, no extra description retain and no retired record copy. The
  descriptor model checks frame allocation at the bootstrap boundary.
- The RCU model counts local CPU lookups. The stack model corrupts each
  inner edge byte while the expected words are cached.

## Follow-up regression checks

- The descriptor model watches two timers in 15 sets with one and then
  500 registrations per timer per set. Moving one timer behind the other
  takes 90 deadline steps and zero registration slot probes. A periodic
  expiry adds 90 steps and 30 slot probes. Delivery checks deletion in the chain,
  one-shot consumption and a change of clock domain.
- Two processes share an instance. A quiet sample of a console, display
  or input node must leave the next process able to probe it.
- The desktop model faults the second select output after admitting
  both ranges. The immediate probe must leave the interest masks intact
  when declining. The ordinary dispatcher copies the first result and
  returns EFAULT for the second.
- At depths 1, 3 and 6, default RAM stat and open query full metadata
  once each. The optional directory index retains its separate parent
  checks. In both configurations, open and close together use three
  descriptor slot lookups and three description-table holds.

## Guest and SDK checks

Build the ten release profiles and consume each exported SDK in ObfuscationOS.
Check standalone kernel boot and OS startup. Repeat the benchmark on a
single CPU and collect per-operation counts and function profiles. The
hosted counters cannot establish instruction totals, real trap or FP costs,
32-bit code generation, hardware page faults or interrupt delivery.

Exercise packed and aligned event records, big-endian fd sets, old select,
time64, O32 stack arguments, signals during armed waits, and partial copies
across a fault. Check socket, terminal and native window traffic, clock
changes, nested edge and one-shot fairness, close and reuse on another CPU,
and inotify open, modify and last-close ordering. Inspect lock and lost-wake
diagnostics under SMP. Measure the longest table hold for timer rearming
and expiry with many aliases and unrelated earlier timers. Test a forked
epoll set across changes in console membership and seat leases, and a
second select output revoked after preflight. Keep receipts in ObfuscationEvidence.
