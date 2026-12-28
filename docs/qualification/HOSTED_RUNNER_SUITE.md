# Hosted runner suite

Slice of `chore/hosted-runners` (Kernel issue #5). Until the P1 review only the
freestanding profile compile and the QEMU boot ran in CI; none of the 198
runners under `scripts/test_*.py` did, and 63 of them no longer built.

## Repairs

Shared causes, fixed in the runner scripts and test fixtures:

- 80 runner source lists gained `src/arch/terminal_power.cpp`
  (`arch::preflight_terminal_power_action` for `src/core/native_shutdown.cpp`);
  lists that reach the page pool, VFS sockets or the UDP service gained
  `src/memory/memory.cpp`, `src/fs/vfs.cpp`, `src/net/native_udp.cpp` or
  `src/syscall/syscall.cpp`.
- 20 test-local execution mocks gained `arch::execution::ownership_report()`; the
  shutdown model's report uses designated fields (`table_pages` had been
  receiving its `executing` flag).
- `src/user/runtime/entry.cpp` asserts the `ok_msghdr`/`ok_cmsghdr` layout only
  when the compiler word matches the profile word. A hosted model of a 32-bit
  profile on a 64-bit host decodes target bytes through `UnixMessageCodec`;
  every real target keeps the assertion.
- Snapshot runners: five runners copied the whole checkout plus the sibling
  ObfuscationOS tree and refused any untracked link; they now copy `include/`,
  `src/` and `tests/`. Runners with hand-picked header lists copy the quoted
  include closure of their inputs (`scripts/hosted_closure.py`), which brings in
  `ok/user/native_signal_config.hpp` (committed since P0; the lists predated its
  includes) and `src/sched/*.inc`.
- Stale expectations behind the link failures: futex and robust-list fixtures
  now create real mapping records (shared-domain keys resolve through them),
  sleep interruption maps its page through the pool, exec fixtures provide a
  hosted entropy source for `AT_RANDOM`, thread-I/O consumes the cancelled
  continuation before its next call, the poll-object reserve uses the
  RAM-scaled `kernel_reserve_pages`, two tests construct `Image` from a
  retirement reservation, the o32 delivery check uses an unassigned flag bit
  (`SA_NOCLDSTOP` is accepted), compile probes pin module ABI 76 and the power
  and mount-info wire checks expect UAPI 0.16.
- `test_linux_bootstrap.py` takes `--toolchain-root`.

## Suite

`scripts/hosted_suite.py` (`xmake hosted-test`) classifies every runner:

| Class | Count | Runs |
| --- | --- | --- |
| self | 193 | always |
| toolchain | 17 | with `--toolchain-root` (ten SysToolchain `<triple>/` trees) |
| fixture | 8 | with `--ext4-fixture`: `scripts/make_clean_ext4_fixture.py` builds the clean journalled image with e2fsprogs (debugfs `jo -c -v 3` gives the CRC32C v3 journal a first Linux mount used to) |
| inputs | 42 | never; `--list` names the images, oracles, OS-built ELFs or SDKs each needs |
| quarantine | 0 | with `--quarantined`; each has a recorded reason |

### Restored coverage

- `native_signal_exec` observes atomic futex access in addition to user copies.
  Its close callback verifies robust-list and clear-TID retirement in the old
  address space before injecting a stack fault. See [robust lists](NATIVE_ROBUST_LISTS.md).
- `native_poll_objects` checks frame-token matching at insertion and rejects a
  corrupted mapping before the backend. A pipe wake completes eight tickets.
  Each owner copies out on its next pick. A surviving exec leader settles its
  cancelled ticket without copying out.
- `native_shutdown_runtime` counts the boot memfd's file table and frame index
  as kernel objects alongside the data page until the descriptor drain.
- `linux_udp_signal` distinguishes TCP accept and UNIX message selectors from
  UDP candidates. It checks the two-word TCP probe separately from the UDP
  argument copy. `linux_udp_sockname` already accounted for both copies.
- `ext4_journalled_mode` and `ext4_directory_mode` give the seed on their private
  image to the test owner (UID 1000, GID 1001). The shared image keeps root
  ownership. `ext4_transaction` derives publication and recovery sequences from
  the input journal, which debugfs and a Linux mount can leave at different
  starting values. It verifies publication and checkpoint past 128 allocated
  inodes, then checks that a bad checksum on the last added inode prevents
  every write and flush. See [ext4 node cache eviction](EXT4_NODE_CACHE.md).
- `native_signal_production` takes `--mode debug` or `--mode release`. It models
  delivery of a running parent's pending exit before reaping and checks group
  signals, stop/continue and native fatal delivery.

`native_child_wait_signal` and `native_process_signal_waits` left quarantine
(`fix/ds-followups-2`). Their failure was the test's own: the all-profile section
entered a thread that no CPU ran, and a capture is taken only for the running
one. Every case that drives the runtime itself passed before and after: `wait4`
and `waitid` ended or restarted by a caught signal, a child that exits at the
same moment, `SIGCHLD` and teardown.

`native_futex_origin` runs the origin model by default. Pass a Linux PPC ELF
and its hash with `--ppc-elf` and `--ppc-elf-sha256` to include publication.
`native_restart_regressions` and `linux_udp_restart` take a pinned SYSV PPC
source ELF and derive Linux metadata. The hosted n64 and PPC backends rebind
their observations from the temporary entry frame to the matching saved
frame. These checks cover restart publication with synthetic traps. They
do not execute the ELF or exercise a guest trap return.

`native_shared_file_owners` and `unix_pathname_models` run suites that
previously had no working runner. Use `scripts/hosted_suite.py --list` for
the current classifications.

CI (`.github/workflows/kernel.yml`): job `hosted-suite` runs the self and
fixture classes in eleven shards; every `build-and-test` job runs
`xmake native-probe`, the configured architecture's QEMU execution probe
(`scope=hardware`; mips64 has none) with the SysToolchain package's compiler and
QEMU. Toolchain runners that need all ten cross toolchains at once run in the
workspace lane.

## Results

At suite introduction with host g++ 13.3 and SysToolchain 0.1.0 (GCC 14.2.0, QEMU 10.2.0),
self 124/124 and toolchain 16/16 pass (`--jobs 16`, 25 minutes), fixture 5/5
pass. Baseline at `6b5c37f` in a fresh worktree: 73 pass, 73 fail, 52 need
inputs (a fresh worktree also lacks the ignored `toolchains/` directory and
generated `tests/fixtures/jbd2_v3.bin` the review run had).

Not covered yet: the 15 `tests/host/run_*.py` drivers (they take slice images
from receipts, like the `inputs` class) and the 42 `inputs` runners, which need
artifacts this repository does not build.

Passing this suite is hosted model and QEMU probe evidence only: no guest
userland, SMP or physical hardware claim.

## Receipts

Validated at module ABI 77 on `feat/linux-personality` `6968183`, which merges the
four P1 review branches, with ObfuscationOS `feat/linux-personality` (guest runs at
`8cb051a`, tip `9d9bae5`): ObfuscationEvidence `receipts/ObfuscationKernel@6968183/feat/linux-personality/{hosted-runners}` (146 pass, none fail).
