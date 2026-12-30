# Hosted CI build time

Each of the eleven CI shards runs up to four runners at a time. This change affects
hosted builds and scheduling only. The supported-call tables, exported layouts,
module ABI 108, freestanding builds and guest qualification requirements are
unchanged.

## Where the time went

The supplied shard 1 log has 22 passes and one timeout in 4,374 seconds.
The runners consumed 16,843 overlapping wall-seconds. Futex buckets stopped
at 3,600 seconds. Robust lists, sleep interruption and syscall origin took
2,427, 2,489 and 2,434 seconds respectively.

Each of those four runners asked xmake for 81 translation units per profile.
Within one ten-profile build the 79 common paths recur ten times but the
target flag changes. The compiler dependency files for the futex models show
75 of those 79 including `ok/arch/arch.hpp`, where the flag selects
`configured_architecture()`. The profile also selects its own `ops.cpp`.
The host machine macros remain those of the host compiler. Neither pointer
width nor a common syscall number establishes equivalence between profiles.

For a given target, robust lists, sleep interruption and syscall origin used
the same flags on all 80 support objects. That alone accounts for 1,600
repeat compilations out of 2,400 support compilations. The x86_64 models for
access semantics, pipe-vector signals, sessions and signal waits added another
320 matching support compilations. Job control compiled its x86_64 support
twice for two different fixtures. Futex operations builds two fixtures per
profile and a third on x86_64. Its lock and thread flags now follow the
same order as futex buckets. The two gate fixtures also repeat the matching
spin-lock builds of `ops.cpp`.

## What is reused

The suite sets `OK_HOSTED_OBJECTS` for participating runners. A retained
xmake project keeps its sources, launcher, project, tool hashes and logs.
The launcher passes probes and links through. Direct builds split their
compile-and-link command and link the resulting objects in source order.
Each runner still executes every binary and validates its own results.

The key includes the driver, GCC front end and assembler digests, ordered
flags, source path, working directory for debug info and GCC preprocessor
output with definitions, line markers and system headers. Preprocessing
runs on every lookup, including xmake dependency generation. Dynamic time
macros, precompiled headers and preprocessing diagnostics bypass reuse.
Misses compile the original source to retain macro diagnostics. A second
preprocessing pass checks stability before publication. Advisory locks
serialize competing misses, a rename publishes the complete object and
a checksum binds the compressed data to the input key. Use only a trusted
store. The checksum detects damage and misplaced objects. A writer with access to
the store could replace both an object and its checksum.

A link map of the i386 futex fixture showed 48 live units after section
collection. The runner keeps these plus the profile backend. Syscall origin
and wait ownership also reach shutdown, terminal power and hotplug. These
runners retain their full sanitizer source lists. The VM transaction fixture
includes the runtime state, diagnostics, loader, module files, SMP and VM
units directly. The pressure, mapped-file and sanitizer fixtures still use
the complete runtime. Both COW and eager builds run all three VM scenarios.
The six lock/gate configurations and generated rank checks remain separate.

## Scheduling and verification

The timing file holds the seconds of 216 runners in the green CI run
52638340287, from before objects were shared, and estimates for the
others. `ext4_durable` is entered with 1,000 seconds instead of its 527:
it took far longer on a loaded host. The
scheduler uses a full cold time for the first build of a group and estimates
one third for subsequent builds that share support. At ten or more shards
the selected all-profile runners are scheduled by profile, grouped by
compatible build flags. Every shard has a distinct output per runner.
Smaller matrices keep those runners whole. Longest groups go to the
least loaded eligible shard. The suite checks the exact multiset of jobs
before applying `--only`.

The default limit is three times the cold time, eight times with
`--sanitize`, with a floor of 30 minutes. New runners without data receive a
1,200-second estimate. An explicit `--timeout` overrides these limits.
A timeout terminates the runner's process group.

CI restores objects by host, shard and helper revision across commits.
Each object must still match the current compiler, flags and preprocessing.
Only successful pushes to main save a new archive, with at most 192 MiB of
compressed objects per job. Pull requests use a local writable copy.

Run `python3 -B scripts/test_hosted_objects.py` for compiler, header, flag,
parallelism, failure, corruption, size limit and retained-project checks.
Run `python3 -B scripts/test_hosted_suite.py` for matrix coverage, balance,
selection, limits, failure reporting and cache policy. These are hosted
checks. They give no evidence of guest execution, AP startup, interrupt
delivery or hardware isolation.

## Measurements on astra/5-citime

User plus system seconds from GNU time on the same loaded host, at nice 10
with at most two build jobs. The cold run started with an empty shared
directory. The warm run reused it with fresh outputs. Each run includes
compilation, linking and execution.

| Runner | Before | Cold | Warm | Warm object hits |
| --- | ---: | ---: | ---: | ---: |
| native_futex_bucket | 2715.54 | 954.07 | 107.09 | 490/490 |
| native_syscall_origin | 1679.61 | 1145.02 | 73.58 | 520/520 |
| native_vm | 1741.95 | 254.01 | 6.25 | 60/60 |
| native_wait_ownership | 198.62 | 135.62 | 3.66 | 52/52 |
| smp_locks | 7.87 | 8.82 | 5.35 | 7/12 |
| Total | 6343.59 | 2497.54 | 195.93 | 1129/1134 |

All five passed in all three runs. Futex and syscall-origin binary digests
matched between cold and warm builds on all ten profiles. The six SMP
configurations cost an extra 0.95 CPU-seconds cold. Debug ranks are generated
under a fresh temporary path, so those forced includes miss across runs.
A separate MIPS robust-list build reused 51 of 81 objects from syscall
origin. Both runners then passed together through shard 3/11 with the
populated store.

For the 221 self and fixture runners, the plan has 500 invocations. Weights
range from 6,209 to 6,219 runner-seconds per shard, averaging 6,214. At four
busy workers this projects to about 26 minutes per shard before setup and
cache transfers. Host load changed over the measurements, including during
the thread races. Only the five-runner speedup was measured. Check the
slowest shard and the average against the next complete CI matrix.
