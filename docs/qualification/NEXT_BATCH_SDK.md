# SDK changes for the scheduler and SMP desktop batch

The two kernel parents both declare module ABI 100. Their public UAPIs are
0.21.0 (scheduler) and 0.20.0 (desktop). The combined worktree keeps 100
and 0.21.0 until integration with main (102 and 0.22.0). Its layouts
already differ from the released ABI 100. Do not ship modules against
these interim numbers.

Apply **103 and 0.23.0 once**, after combining main's interfaces with
`OK_SYS_CHILD_EVENTS` (1036, feature version 1), the desktop services and
the larger TCP tables. Keep SDK manifest schema 1. Keep each independent
feature version unless its own wire contract changes.

## Kernel producer

- In `include/ok/core/module.hpp` update `kernel_module_abi_version` and
  the cohort comment. In `include/ok/uapi/syscall.h` set the minor to 23.
- Set each module ABI marker below to 103. Paths are relative to
  `include/ok/`.

| Directory | Headers |
| --- | --- |
| `fs/` | `ext4_directory_create_sdk_profile.hpp`, `ext4_mounted_common_profile.hpp` |
| `net/` | `native_tcp_sdk_profile.hpp`, `native_udp_sdk_profile.hpp` |
| `sched/` | `unix_pathname_sdk_profile.hpp` |
| `user/` | `native_console_control_profile.hpp`, `native_group_signal_profile.hpp`, `native_job_control_profile.hpp`, `native_metadata_profile.hpp`, `native_pty_profile.hpp`, `native_sessions_profile.hpp`, `native_tty_profile.hpp` |
| `user/` | `native_futex_requeue_sdk_profile.hpp`, `native_futex_wake_operation_sdk_profile.hpp`, `native_shared_files_sdk_profile.hpp` |

- Update `tools/export_sdk.py` in the UAPI define table, all 15 profile
  literals, `validate_module_abi`, `validate_uapi_version`, SDK and ABI
  diagnostics (including contract parsing and init/adoption checks) and
  the manifest's `abi_version`. Retain the child-events directive checks.
- Update the current versions in `docs/USERLAND.md` and
  `docs/modules/modules.md`. Add the release entry and retire the interim
  warning. Keep the introduction versions in the ABI history,
  `docs/modules/process-resources.md` and `docs/qualification/NATIVE_CHILD_EVENTS.md`.

## Kernel tests

Update positive declarations, assertions, manifest expectations, diagnostics
and replacement strings. Include superseded versions through ABI 102 and
UAPI minor 22 in rejection cases. Move future controls to 104 and 24.

| Directory | Files |
| --- | --- |
| `tests/host/` | `directory_create_sdk_contract_tests.py`, `futex_requeue_sdk_contract_tests.py`, `futex_wake_operation_sdk_contract_tests.py`, `mount_info_sdk_contract_tests.py` |
| `tests/host/` | `native_pty_sdk_contract_tests.py`, `native_tty_sdk_contract_tests.py`, `shared_file_sdk_contract_tests.py`, `unix_pathname_sdk_contract_tests.py` |
| `tests/host/` | `sdk_boot_archive_receipt_tests.py`, `test_native_signal_export.py` (including synthetic SDK headers) |
| `tests/host/` | `ext4_create_compile.cpp`, `ext4_first_data_compile.cpp`, `ext4_mounted_compile.cpp`, `native_metadata_tests.cpp`, `native_mount_info_tests.cpp`, `persistent_sync_compile.cpp`, `persistent_sync_tests.cpp` |
| `tests/kernel/` | `points/shutdown_checks.hpp`, `roadmap/linux_abi_tests.cpp`, `roadmap/module_tests.cpp` (include 98 through 102 in the retired ABI table) |
| `tests/native/` | `mount_retention_probe.cpp`, `native_mount_info_wire_compile.cpp`, `native_power_wire_compile.c`, `native_udp_sdk_profile_compile.cpp` |

Recompile the macro-derived peers `tests/native/native_mount_info_wire_compile.c`
and `tests/native/native_power_wire_compile.cpp` with the new headers.

## Paired ObfuscationOS worktree

- In `tools/kernel_sdk.py` reconcile all profile expectations, version
  checks and diagnostics, and the manifest ABI. Keep module export and
  service checks for both branches. Match `native_tcp_sdk_profile.hpp`
  exactly, including 192 streams, 160 connections, 32 listeners, 64 backlog
  entries, 16384 bytes in each direction, a 1460-byte segment and poll
  budget 8.
- In `tests/tools/test_kernel_sdk.py` update the synthetic UAPI and
  profile headers, module and manifest fixtures, TCP capacities,
  diagnostic strings and rejected version ranges. The current negative
  controls include 103 and minor 23.
- In `tools/check_uapi.py` update the minor and include both child-events
  definitions. In `lib/okcrt/src/power.c` update the exact version assertion
  and diagnostic.
- Regenerate every architecture/mode SDK, including the export table,
  manifest and hashes. Verify standalone boot and rebuild the distribution
  extension, native modules and userland against the matching exported SDK.
  Check that the paired build refuses old headers, tables and manifests.
