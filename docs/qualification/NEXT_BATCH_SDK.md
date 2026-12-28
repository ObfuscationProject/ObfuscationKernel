# Alpha 2 SDK integration checklist

The joined kernel exports **module ABI 103 and UAPI 0.23.0** with manifest
schema 1. It combines the window and file interfaces, child events (1036,
version 1), process jobs (1037 to 1040, version 1), playback v1, desktop
services, 1,024 process slots and larger TCP tables.
The futex requeue guarantee is 1,024 even with more runtime thread slots.
Keep the following checks together when regenerating the SDK.

## Kernel producer

- In `include/ok/core/module.hpp` check `kernel_module_abi_version` and
  the cohort comment. In `include/ok/uapi/syscall.h` verify minor 23.
- Check each module ABI marker below for 103. Paths are relative to
  `include/ok/`.

| Directory | Headers |
| --- | --- |
| `fs/` | `ext4_directory_create_sdk_profile.hpp`, `ext4_mounted_common_profile.hpp` |
| `net/` | `native_tcp_sdk_profile.hpp`, `native_udp_sdk_profile.hpp` |
| `sched/` | `unix_pathname_sdk_profile.hpp` |
| `user/` | `native_console_control_profile.hpp`, `native_group_signal_profile.hpp`, `native_job_control_profile.hpp`, `native_metadata_profile.hpp`, `native_process_jobs_profile.hpp`, `native_pty_profile.hpp`, `native_sessions_profile.hpp`, `native_tty_profile.hpp` |
| `user/` | `native_futex_requeue_sdk_profile.hpp`, `native_futex_wake_operation_sdk_profile.hpp`, `native_shared_files_sdk_profile.hpp` |

- Check `tools/export_sdk.py` in the UAPI define table, all 16 profile
  literals, `validate_module_abi`, `validate_uapi_version`, SDK and ABI
  diagnostics (including contract parsing and init/adoption checks) and
  the manifest's `abi_version`. Retain the child-events directive checks.
- Check the current versions in `docs/USERLAND.md` and
  `docs/modules/modules.md`. Keep the introduction versions in the ABI history,
  `docs/modules/process-resources.md` and `docs/qualification/NATIVE_CHILD_EVENTS.md`.

## Kernel tests

Check positive declarations, assertions, manifest expectations, diagnostics
and replacement strings. Include superseded versions through ABI 102 and
UAPI minor 22 in rejection cases. Keep future controls at 104 and 24.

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
