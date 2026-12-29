# Astra 3 readiness and file lifetime

## Measurement boundary

The supplied one-CPU x86_64 release SDK profiles are from
`whole-0fe8ce12`. The benchmark in `tests/linux/bench` polls one counter,
waits for one event among 16 counters and holds a file open across
repeated read-only opens and closes. The profiles report instructions
per trap. Divide a row by its calls per trap to estimate one invocation.
Count both syscalls for an open/close pair.

| Operation | Supplied instructions per operation | Guest goal |
| --- | ---: | ---: |
| poll1 | 7,583 | below 3,000 |
| epoll16 | 8,193 | below 3,000 |
| open_close | 20,466 | below 14,000 |
| getpid | 1,256 | below 1,150 |
| pread4k | 10,853 | regression control |

## Hosted checks

- The loop model counts entries, captures, scheduler picks, provider probes,
  locks and page-pool work. The last trap crosses the return budget.
  Eight calls use one capture and one pick. For 16, 64 and 1024 pipe
  registrations, the idle runs visit zero providers and the one-ready
  runs visit eight. The eventfd runs use 11 description-table holds for
  eight polls and 23 for eight epoll waits. Neither allocates a wait object.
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
diagnostics under SMP. Keep receipts in ObfuscationEvidence.
