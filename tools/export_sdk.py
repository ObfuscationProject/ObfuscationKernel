#!/usr/bin/env python3
"""Export a relocatable, architecture-specific kernel SDK from built artifacts."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import shlex
import stat
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

COMMON_PROFILE = "serialized-common-eight-family-directory-create-ordered-free-init-zero-refill-optional-revoke-legacy-v4"
NATIVE_TERMINATION_PROFILE = "bootcpu-positive-pid-probe-term-kill-deferred-v1"
NATIVE_CONSOLE_INPUT_PROFILE = "pid1-issued-epoch-fork-exec-leader-revoke-ntty-compat-default-v2"
NATIVE_CONSOLE_INPUT_PROFILE_HEADER = "ok/sched/console_input_profile.hpp"
NATIVE_CONSOLE_INPUT_HEADERS = (
    NATIVE_CONSOLE_INPUT_PROFILE_HEADER, "ok/sched/console_input.hpp",
    "ok/sched/scheduler.hpp", "ok/uapi/syscall.h", "ok/core/types.hpp",
)
NATIVE_CONSOLE_INPUT_DEFINES = {
    "OK_UAPI_VERSION_MAJOR": "0", "OK_UAPI_VERSION_MINOR": "23", "OK_UAPI_VERSION_PATCH": "0",
    "OK_NATIVE_CONSOLE_LEASE_VERSION": "1", "OK_CONSOLE_EPOCH_MAX": "0x3fffffffU",
    "OK_SYS_CONSOLE_CLAIM": "1028ULL", "OK_SYS_CONSOLE_REVOKE": "1029ULL",
    "OK_SYS_CONSOLE_FLUSH": "1030ULL",
}

NATIVE_PERSISTENT_SYNC_PROFILE = "retained-linked-mounted-ordered-journal-device-flush-v1"
NATIVE_PERSISTENT_SYNC_PROFILE_HEADER = "ok/fs/persistent_sync_profile.hpp"
NATIVE_PERSISTENT_SYNC_HEADERS = (
    NATIVE_PERSISTENT_SYNC_PROFILE_HEADER, "ok/fs/vfs.hpp", "ok/fs/ext4/mount.hpp",
    "ok/posix/posix.hpp", "ok/uapi/syscall.h", "ok/core/types.hpp",
)

NATIVE_MOUNT_INFO_PROFILE = "global-nine-slot-read-only-derived-generation-v1"
NATIVE_MOUNT_INFO_PROFILE_HEADER = "ok/fs/mount_snapshot_profile.hpp"
NATIVE_MOUNT_INFO_HEADERS = (NATIVE_MOUNT_INFO_PROFILE_HEADER, "ok/fs/mount_snapshot.hpp",
                             "ok/user/native_mount_info.hpp", "ok/fs/vfs.hpp", "ok/uapi/syscall.h")
NATIVE_MOUNT_INFO_DEFINES = {
    "OK_NATIVE_MOUNT_INFO_VERSION": "1", "OK_SYS_MOUNT_INFO": "1034ULL",
    "OK_MOUNT_INFO_CAPACITY": "9U", "OK_MOUNT_INFO_PATH_CAPACITY": "256U",
    "OK_MOUNT_STATE_UNUSED": "0U", "OK_MOUNT_STATE_UNDERLYING_RAM": "1U",
    "OK_MOUNT_STATE_BORROWED": "2U", "OK_MOUNT_STATE_OWNED_PROVIDER": "3U",
    "OK_MOUNT_STATE_OWNED_RAM": "4U", "OK_MOUNT_STATE_DETACHED": "5U",
}


def validate_native_mount_info_profile(headers: Path) -> None:
    """Admit the exact bounded, pointer-free, observational native inventory."""
    for name in NATIVE_MOUNT_INFO_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK mount inventory header missing: " + name)
    source = (headers / NATIVE_MOUNT_INFO_PROFILE_HEADER).read_text()
    if not source.isascii() or any(token in source for token in ('\\', '??', '%:')):
        raise ValueError("kernel SDK mount inventory profile syntax mismatch")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::fs", "{",
                'inline constexpr std::string_view native_mount_snapshot_profile = "global-nine-slot-read-only-derived-generation-v1";',
                "inline constexpr u32 native_mount_snapshot_version = 1;",
                "inline constexpr u32 native_mount_snapshot_slots = 9;",
                "inline constexpr u32 native_mount_snapshot_path_bytes = 256;",
                "inline constexpr u32 native_mount_snapshot_wire_bytes = 288;", "} // namespace ok::fs"]
    if lines != expected:
        raise ValueError("kernel SDK mount inventory profile mismatch")
    validate_native_credentials_profile(headers)
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    source = (headers / "ok/uapi/syscall.h").read_text()
    if not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source):
        raise ValueError("kernel SDK mount inventory UAPI syntax mismatch")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for line in directives:
        if line.startswith("#define ") and not re.match(r"#define OK_[A-Z0-9_]+(?:\s|\(|$)", line):
            raise ValueError("kernel SDK mount inventory UAPI local macro mismatch")
    for name, value in NATIVE_MOUNT_INFO_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + name + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK mount inventory UAPI mismatch: " + name)
    code = re.sub(r"^[ \t]*#.*$", "", source, flags=re.MULTILINE)
    records = re.findall(r"\bstruct\s+ok_mount_info\s*\{([^{}]*)\}\s*;", code)
    fields = ("uint32_t version; uint32_t size; uint32_t generation; uint32_t slot; "
              "uint32_t capacity; uint32_t state; uint32_t parent_id; uint32_t path_length; char path[OK_MOUNT_INFO_PATH_CAPACITY];")
    normalize = lambda value: re.findall(r"[A-Za-z_][A-Za-z_0-9]*|[0-9]+|[^\s]", value)
    if (len(records) != 1 or normalize(records[0]) != normalize(fields) or
            len(re.findall(r"\bok_mount_info\b", code)) != 1):
        raise ValueError("kernel SDK mount inventory wire layout mismatch")


NATIVE_SESSIONS_PROFILE = "bootcpu-serialized-process-group-session-console-pty-jobctl-lifecycle-v4"
NATIVE_SESSIONS_PROFILE_HEADER = "ok/user/native_sessions_profile.hpp"
NATIVE_SESSIONS_HEADERS = (
    NATIVE_SESSIONS_PROFILE_HEADER, "ok/sched/resources.hpp", "ok/sched/scheduler.hpp",
    "ok/posix/posix.hpp", "ok/syscall/syscall.hpp", "ok/uapi/syscall.h",
    "ok/core/module.hpp", "ok/core/types.hpp", "ok/user/linux_bootstrap.hpp",
    "ok/abi/linux_profile_data.hpp",
)
NATIVE_SESSIONS_DEFINES = {
    "OK_NATIVE_SESSIONS_VERSION": "4", "OK_SYS_SETPGID": "109ULL",
    "OK_SYS_GETPGRP": "111ULL", "OK_SYS_SETSID": "112ULL",
    "OK_SYS_GETPGID": "121ULL", "OK_SYS_GETSID": "124ULL", "OK_ESRCH": "3",
}


def validate_native_sessions_profile(headers: Path) -> None:
    """Admit bounded process membership with a derived console or PTY controlling terminal."""
    for name in NATIVE_SESSIONS_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native sessions header missing: " + name)
    source = (headers / NATIVE_SESSIONS_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in ('\\', '??', '%:'))):
        raise ValueError("kernel SDK native sessions profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_sessions_profile = "bootcpu-serialized-process-group-session-console-pty-jobctl-lifecycle-v4";',
        'inline constexpr u32 native_sessions_version = 4;',
        'inline constexpr u32 native_sessions_module_abi = 104;',
        'inline constexpr u32 native_sessions_pid_bits = 32;',
        'inline constexpr u32 native_sessions_process_capacity = 1024;',
        'inline constexpr u32 native_sessions_fork_inherits = 1;',
        'inline constexpr u32 native_sessions_exec_preserves = 1;',
        'inline constexpr u32 native_sessions_reparent_preserves = 1;',
        'inline constexpr u32 native_sessions_controlling_tty = 1;',
        'inline constexpr u32 native_sessions_ctty_derived = 1;',
        'inline constexpr u32 native_sessions_orphaned_group_hup = 1;',
        'inline constexpr u32 native_sessions_pty = 1;',
        'inline constexpr u32 native_sessions_job_control = 1;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native sessions profile mismatch")
    validate_module_abi(headers / "ok/core/module.hpp")
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    validate_native_credentials_profile(headers)
    source = (headers / "ok/uapi/syscall.h").read_text()
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in NATIVE_SESSIONS_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK native sessions UAPI mismatch: " + name)


NATIVE_GROUP_SIGNAL_PROFILE = 'bootcpu-signed32-current-negative-pgid-probe-all-signals-stop-continue-orphan-hupcont-same-session-cont-partial-v3'
NATIVE_GROUP_SIGNAL_PROFILE_HEADER = "ok/user/native_group_signal_profile.hpp"
NATIVE_GROUP_SIGNAL_HEADERS = (
    NATIVE_GROUP_SIGNAL_PROFILE_HEADER, "ok/user/native_signal_target.hpp",
    "ok/user/native_process_group_signal.hpp",
    "ok/sched/resources.hpp", "ok/sched/scheduler.hpp", "ok/uapi/signal.h",
    "ok/uapi/syscall.h", "ok/core/module.hpp", "ok/core/types.hpp",
)


def validate_native_group_signal_profile(headers: Path) -> None:
    """Admit serialized group signals with stop/continue and orphaned-group hangups."""
    for name in NATIVE_GROUP_SIGNAL_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native group signal header missing: " + name)
    source = (headers / NATIVE_GROUP_SIGNAL_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError("kernel SDK native group signal profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_group_signal_profile = "bootcpu-signed32-current-negative-pgid-probe-all-signals-stop-continue-orphan-hupcont-same-session-cont-partial-v3";',
        'inline constexpr u32 native_group_signal_version = 3;',
        'inline constexpr u32 native_group_signal_module_abi = 104;',
        'inline constexpr u32 native_group_signal_pid_bits = 32;',
        'inline constexpr u32 native_group_signal_process_capacity = 1024;',
        'inline constexpr u32 native_group_signal_current_group = 1;',
        'inline constexpr u32 native_group_signal_negative_group = 1;',
        'inline constexpr u32 native_group_signal_probe = 1;',
        'inline constexpr u32 native_group_signal_term = 15;',
        'inline constexpr u32 native_group_signal_kill = 9;',
        'inline constexpr u32 native_group_signal_deferred_fatal = 1;',
        'inline constexpr u32 native_group_signal_partial_success = 1;',
        'inline constexpr u32 native_group_signal_default_actions = 1;',
        'inline constexpr u32 native_group_signal_same_session_continue = 1;',
        'inline constexpr u32 native_group_signal_orphan_hangup = 1;',
        'inline constexpr u32 native_group_signal_broadcast = 0;',
        'inline constexpr u32 native_group_signal_stop_continue = 1;',
        'inline constexpr u32 native_group_signal_controlling_tty = 1;',
        'inline constexpr u32 native_group_signal_job_control = 1;',
        'inline constexpr u32 native_group_signal_smp = 0;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native group signal profile mismatch")
    validate_native_sessions_profile(headers)
    validate_native_termination_profile(headers)


NATIVE_CONSOLE_CONTROL_PROFILE = "bootcpu-lease-epoch-explicit-console-pty-session-foreground-sigttin-sigttou-pid32-ioctl-v2"
NATIVE_CONSOLE_CONTROL_PROFILE_HEADER = "ok/user/native_console_control_profile.hpp"
# Each implementation boundary used by this capability is explicitly hashed.
# The OS still links the exported library and never compiles kernel sources.
NATIVE_CONSOLE_CONTROL_HEADERS = (
    NATIVE_CONSOLE_CONTROL_PROFILE_HEADER, "ok/sched/console_control.hpp",
    "ok/sched/console_input.hpp", "ok/sched/console_input_profile.hpp",
    "ok/sched/resources.hpp", "ok/sched/scheduler.hpp", "ok/posix/posix.hpp",
    "ok/syscall/syscall.hpp", "ok/syscall/linux.hpp", "ok/user/console_control_dispatch.hpp",
    "ok/user/linux_bootstrap.hpp", "ok/abi/linux_console_ioctl.hpp",
    "ok/abi/linux_user.hpp", "ok/abi/linux_profile_data.hpp",
    "ok/user/native_sessions_profile.hpp", "ok/user/native_group_signal_profile.hpp",
    "ok/sched/terminal.hpp", "ok/abi/linux_termios.hpp",
    "ok/uapi/syscall.h", "ok/core/module.hpp", "ok/core/types.hpp",
)
NATIVE_CONSOLE_CONTROL_DEFINES = {
    "OK_NATIVE_CONSOLE_CONTROL_VERSION": "2", "OK_SYS_IOCTL": "16ULL",
    "OK_TIOCSCTTY": "0x540eU", "OK_TIOCGSID": "0x5429U",
    "OK_TIOCGPGRP": "0x540fU", "OK_TIOCSPGRP": "0x5410U",
    "OK_EBADF": "9", "OK_EACCES": "13", "OK_EFAULT": "14", "OK_EIO": "5",
    "OK_EPERM": "1", "OK_ESRCH": "3", "OK_ENOTTY": "25", "OK_EOPNOTSUPP": "95",
}


def validate_native_console_control_profile(headers: Path) -> None:
    """Admit console and PTY foreground control with SIGTTIN/SIGTTOU job control."""
    for name in NATIVE_CONSOLE_CONTROL_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native console control header missing: " + name)
    source = (headers / NATIVE_CONSOLE_CONTROL_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError("kernel SDK native console control profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_console_control_profile = "bootcpu-lease-epoch-explicit-console-pty-session-foreground-sigttin-sigttou-pid32-ioctl-v2";',
        'inline constexpr u32 native_console_control_version = 2;',
        'inline constexpr u32 native_console_control_module_abi = 104;',
        'inline constexpr u32 native_console_control_serialized_boot_cpu = 1;',
        'inline constexpr u32 native_console_control_lease_epoch = 1;',
        'inline constexpr u32 native_console_control_explicit_acquire = 1;',
        'inline constexpr u32 native_console_control_original_lease_session_leader = 1;',
        'inline constexpr u32 native_console_control_foreground_read = 1;',
        'inline constexpr u32 native_console_control_background_eio = 0;',
        'inline constexpr u32 native_console_control_background_sigttin = 1;',
        'inline constexpr u32 native_console_control_background_sigttou = 1;',
        'inline constexpr u32 native_console_control_same_session_background_control = 1;',
        'inline constexpr u32 native_console_control_zombie_group_until_reap = 1;',
        'inline constexpr u32 native_console_control_pid_bytes = 4;',
        'inline constexpr u32 native_console_control_native_uniform_requests = 1;',
        'inline constexpr u32 native_console_control_linux_generated_requests = 1;',
        'inline constexpr u32 native_console_control_auto_open_acquire = 1;',
        'inline constexpr u32 native_console_control_console_auto_open_acquire = 0;',
        'inline constexpr u32 native_console_control_dev_tty = 1;',
        'inline constexpr u32 native_console_control_noctty_open = 1;',
        'inline constexpr u32 native_console_control_force_steal = 0;',
        'inline constexpr u32 native_console_control_empty_foreground_replaced = 0;',
        'inline constexpr u32 native_console_control_pty = 1;',
        'inline constexpr u32 native_console_control_termios = 1;',
        'inline constexpr u32 native_console_control_stop_continue = 1;',
        'inline constexpr u32 native_console_control_job_control = 1;',
        'inline constexpr u32 native_console_control_smp = 0;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native console control profile mismatch")
    validate_native_sessions_profile(headers)
    validate_native_group_signal_profile(headers)
    validate_native_console_input_profile(headers)
    source = (headers / "ok/uapi/syscall.h").read_text()
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in NATIVE_CONSOLE_CONTROL_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK native console control UAPI mismatch: " + name)


NATIVE_PTY_PROFILE = "bootcpu-native-pair-devpts-counted-endpoints-ntty-hangup-v2"
NATIVE_PTY_PROFILE_HEADER = "ok/user/native_pty_profile.hpp"
# Hash each owner, reservation and publication boundary; these are admission
# dependencies, not evidence that a target executed the transport.
NATIVE_PTY_HEADERS = (
    NATIVE_PTY_PROFILE_HEADER, "ok/sched/raw_pty_transport.hpp",
    "ok/sched/pty_pair.hpp", "ok/sched/resources.hpp", "ok/sched/scheduler.hpp",
    "ok/sched/descriptor_reservation.hpp", "ok/user/native_pty_pair_dispatch.hpp",
    "ok/sched/terminal.hpp", "ok/tty/termios.hpp", "ok/tty/n_tty.hpp", "ok/fs/terminal_node.hpp",
    "ok/syscall/syscall.hpp", "ok/uapi/syscall.h", "ok/core/module.hpp", "ok/core/types.hpp",
)
NATIVE_PTY_DEFINES = {
    "OK_SYS_PTY_PAIR": "1035ULL", "OK_NATIVE_PTY_PAIR_VERSION": "1U",
    "OK_NATIVE_PTY_NONBLOCK": "0x0800U", "OK_NATIVE_PTY_CLOEXEC": "0x080000U",
}


def validate_native_pty_profile(headers: Path) -> None:
    """Admit the eight shared PTY pairs: raw native pairs and /dev/ptmx terminals."""
    for name in NATIVE_PTY_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native PTY header missing: " + name)
    source = (headers / NATIVE_PTY_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError("kernel SDK native PTY profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_pty_profile = "bootcpu-native-pair-devpts-counted-endpoints-ntty-hangup-v2";',
        'inline constexpr u32 native_pty_version = 2;',
        'inline constexpr u32 native_pty_module_abi = 104;',
        'inline constexpr u32 native_pty_pair_capacity = 8;',
        'inline constexpr u32 native_pty_queue_capacity = 4096;',
        'inline constexpr u32 native_pty_canonical_capacity = 4096;',
        'inline constexpr u32 native_pty_echo_capacity = 512;',
        'inline constexpr u32 native_pty_generation_bits = 64;',
        'inline constexpr u32 native_pty_descriptor_bytes = 4;',
        'inline constexpr u32 native_pty_pair_output_bytes = 8;',
        'inline constexpr u32 native_pty_serialized_boot_cpu = 1;',
        'inline constexpr u32 native_pty_raw = 1;',
        'inline constexpr u32 native_pty_retained_ofd_waits = 1;',
        'inline constexpr u32 native_pty_unconditional_hangup = 1;',
        'inline constexpr u32 native_pty_slave_master_closed_poll_error = 1;',
        'inline constexpr u32 native_pty_master_slave_closed_poll_error = 0;',
        'inline constexpr u32 native_pty_open_counts = 1;',
        'inline constexpr u32 native_pty_dormant_slave_read_block = 1;',
        'inline constexpr u32 native_pty_master_slave_closed_eio = 1;',
        'inline constexpr u32 native_pty_ptmx_hangup_discard = 1;',
        'inline constexpr u32 native_pty_raw_hangup_drain = 1;',
        'inline constexpr u32 native_pty_scm_rights = 0;',
        'inline constexpr u32 native_pty_linux_creation = 1;',
        'inline constexpr u32 native_pty_slave_reopen = 1;',
        'inline constexpr u32 native_pty_termios = 1;',
        'inline constexpr u32 native_pty_controlling_terminal = 1;',
        'inline constexpr u32 native_pty_terminal_signals = 1;',
        'inline constexpr u32 native_pty_job_control = 1;',
        'inline constexpr u32 native_pty_devpts = 1;',
        'inline constexpr u32 native_pty_smp = 0;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native PTY profile mismatch")
    validate_module_abi(headers / "ok/core/module.hpp")
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    source = (headers / "ok/uapi/syscall.h").read_text()
    if not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source):
        raise ValueError("kernel SDK native PTY UAPI requires canonical ASCII lines")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    conditions = [line for line in directives if re.match(r"#\s*(?:if|ifdef|ifndef|elif|else|endif)\b", line)]
    if conditions != ["#ifndef OK_UAPI_SYSCALL_H", "#endif"]:
        raise ValueError("kernel SDK native PTY UAPI must be unconditional within its include guard")
    if directives[:2] != ["#ifndef OK_UAPI_SYSCALL_H", "#define OK_UAPI_SYSCALL_H"] or directives[-1:] != ["#endif"]:
        raise ValueError("kernel SDK native PTY UAPI requires its canonical include guard")
    for name, value in NATIVE_PTY_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#\s*define\s+" + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value] or any(
                re.match(r"#\s*undef\s+" + re.escape(name) + r"(?:\s|$)", line) for line in directives):
            raise ValueError("kernel SDK native PTY UAPI mismatch: " + name)


NATIVE_TTY_PROFILE = "bootcpu-ntty-template-console-pts8-devfs-ptmx-tty-console-v1"
NATIVE_TTY_PROFILE_HEADER = "ok/user/native_tty_profile.hpp"
# Terminal objects, the N_TTY template, the device nodes and the open path;
# hashed admission dependencies, not evidence that a target ran a terminal.
NATIVE_TTY_HEADERS = (
    NATIVE_TTY_PROFILE_HEADER, "ok/tty/termios.hpp", "ok/tty/n_tty.hpp",
    "ok/sched/terminal.hpp", "ok/sched/terminal_open.hpp", "ok/sched/raw_pty_transport.hpp",
    "ok/sched/scheduler.hpp", "ok/fs/terminal_node.hpp", "ok/fs/devfs.hpp",
    "ok/abi/linux_termios.hpp", "ok/abi/linux_profile_data.hpp",
    "ok/user/console_control_dispatch.hpp", "ok/uapi/termios.h", "ok/uapi/syscall.h",
    "ok/core/module.hpp", "ok/core/types.hpp",
)
NATIVE_TTY_DEFINES = {
    "OK_NATIVE_TTY_VERSION": "1", "OK_TCGETS": "0x5401U", "OK_TCSETS": "0x5402U",
    "OK_TCSETSW": "0x5403U", "OK_TCSETSF": "0x5404U", "OK_TCSBRK": "0x5409U",
    "OK_TCFLSH": "0x540bU", "OK_TIOCGWINSZ": "0x5413U", "OK_TIOCSWINSZ": "0x5414U",
    "OK_FIONREAD": "0x541bU", "OK_TIOCNOTTY": "0x5422U", "OK_TIOCGPTN": "0x80045430U",
    "OK_TIOCSPTLCK": "0x40045431U", "OK_PTS_MAJOR": "136U", "OK_PTS_CAPACITY": "8U",
    "OK_O_NOCTTY": "0x0100U", "OK_EINTR": "4", "OK_ENXIO": "6", "OK_ENOSPC": "28",
}
NATIVE_TERMIOS_DEFINES = {
    "OK_NCCS": "19", "OK_VINTR": "0", "OK_VQUIT": "1", "OK_VERASE": "2", "OK_VKILL": "3",
    "OK_VEOF": "4", "OK_VTIME": "5", "OK_VMIN": "6", "OK_VSWTC": "7", "OK_VSTART": "8",
    "OK_VSTOP": "9", "OK_VSUSP": "10", "OK_VEOL": "11", "OK_VREPRINT": "12",
    "OK_VDISCARD": "13", "OK_VWERASE": "14", "OK_VLNEXT": "15", "OK_VEOL2": "16",
    "OK_ICRNL": "0x00000100U", "OK_IXON": "0x00000400U", "OK_IUTF8": "0x00004000U",
    "OK_OPOST": "0x00000001U", "OK_ONLCR": "0x00000004U", "OK_CS8": "0x00000030U",
    "OK_CREAD": "0x00000080U", "OK_HUPCL": "0x00000400U", "OK_CLOCAL": "0x00000800U",
    "OK_B38400": "0x0000000fU", "OK_B115200": "0x00001002U", "OK_ISIG": "0x00000001U",
    "OK_ICANON": "0x00000002U", "OK_ECHO": "0x00000008U", "OK_ECHOE": "0x00000010U",
    "OK_ECHOK": "0x00000020U", "OK_ECHONL": "0x00000040U", "OK_NOFLSH": "0x00000080U",
    "OK_TOSTOP": "0x00000100U", "OK_ECHOCTL": "0x00000200U", "OK_ECHOKE": "0x00000800U",
    "OK_IEXTEN": "0x00008000U", "OK_TCIFLUSH": "0", "OK_TCOFLUSH": "1", "OK_TCIOFLUSH": "2",
}
NATIVE_TERMIOS_RECORDS = {
    "ok_termios": "{ uint32_t c_iflag; uint32_t c_oflag; uint32_t c_cflag; uint32_t c_lflag; "
                  "uint8_t c_line; uint8_t c_cc[OK_NCCS]; }",
    "ok_winsize": "{ uint16_t ws_row; uint16_t ws_col; uint16_t ws_xpixel; uint16_t ws_ypixel; }",
}


def uapi_contract_directives(path: Path, guard: str, conditions: list[str], label: str) -> tuple[str, list[str]]:
    """Return comment-free code and directives of a C UAPI with a fixed conditional shape."""
    source = path.read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError(f"kernel SDK {label} UAPI requires canonical ASCII lines")
    code = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                  source, flags=re.DOTALL)
    if "/*" in code or "*/" in code:
        raise ValueError(f"kernel SDK {label} UAPI has unsupported syntax")
    directives = [" ".join(line.split()) for line in code.split("\n") if line.lstrip().startswith("#")]
    found = [line for line in directives if re.match(r"#\s*(?:if|ifdef|ifndef|elif|else|endif)\b", line)]
    if (found != conditions or directives[:2] != ["#ifndef " + guard, "#define " + guard] or
            directives[-1:] != ["#endif"] or any(re.match(r"#\s*undef\b", line) for line in directives)):
        raise ValueError(f"kernel SDK {label} UAPI must be unconditional within its include guard")
    if "#ifdef __cplusplus" in conditions:
        # The language branches may hold only matching assertions; every pinned
        # definition and record must sit outside them, where C consumers see it.
        lines = [" ".join(line.split()) for line in code.split("\n")]
        start = lines.index("#ifdef __cplusplus")
        middle = lines.index("#else", start)
        end = lines.index("#endif", middle)
        cxx = [line for line in lines[start + 1:middle] if line]
        c = [line for line in lines[middle + 1:end] if line]
        if (not cxx or any(not re.fullmatch(r"static_assert\([^;{}]*\);", line) for line in cxx) or
                c != ["_S" + line[1:] for line in cxx]):
            raise ValueError(f"kernel SDK {label} UAPI language branches may hold only matching assertions")
        code = "\n".join("" if start <= index <= end else line
                         for index, line in enumerate(code.split("\n")))
        directives = [" ".join(line.split()) for line in code.split("\n") if line.lstrip().startswith("#")]
    return code, directives


def require_uapi_defines(directives: list[str], defines: dict[str, str], label: str) -> None:
    for name, value in defines.items():
        definitions = [line for line in directives if re.match(r"#\s*define\s+" + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError(f"kernel SDK {label} UAPI mismatch: " + name)


def require_uapi_records(code: str, records: dict[str, str], label: str) -> None:
    flat = " ".join(code.split())
    for name, body in records.items():
        found = re.findall(r"\bstruct " + name + r"\s*(\{[^}]*\})\s*;", flat)
        if [" ".join(item.replace("{", "{ ").replace("}", " }").replace(";", "; ").split()) for item in found] != [body] or \
                len(re.findall(r"\bstruct " + name + r"\s*\{", flat)) != 1:
            raise ValueError(f"kernel SDK {label} UAPI record mismatch: " + name)


NATIVE_AUDIO_PROFILE = "ok.audio.playback.v1"
NATIVE_AUDIO_HEADERS = (
    "ok/audio/device.hpp", "ok/audio/service.hpp", "ok/audio/node.hpp",
    "ok/core/module_abi.hpp", "ok/uapi/audio.h", "ok/arch/pci_config.hpp",
    "ok/interrupt/platform.hpp", "ok/interrupt/irq_chip.hpp",
)
NATIVE_AUDIO_DEFINES = {
    "OK_AUDIO_UAPI_VERSION": "1U", "OK_AUDIO_S16LE": "1U", "OK_AUDIO_RATE": "48000U",
    "OK_AUDIO_CHANNELS": "2U", "OK_AUDIO_PERIOD_FRAMES": "960U", "OK_AUDIO_PERIOD_BYTES": "3840U",
    "OK_AUDIO_PERIODS": "6U", "OK_AUDIO_TARGET": "5U", "OK_AUDIO_REFILL": "3U",
    "OK_AUDIO_ACQUIRED": "1U", "OK_AUDIO_CONFIGURED": "2U", "OK_AUDIO_PREPARED": "3U",
    "OK_AUDIO_RUNNING": "4U", "OK_AUDIO_DRAINING": "5U", "OK_AUDIO_XRUN": "6U",
    "OK_AUDIO_POSITION_UNCERTAIN": "1U",
    "OK_AUDIO_IOC_GET_INFO": "0x6f410001U", "OK_AUDIO_IOC_ACQUIRE": "0x6f410002U",
    "OK_AUDIO_IOC_CONFIGURE": "0x6f410003U", "OK_AUDIO_IOC_PREPARE": "0x6f410004U",
    "OK_AUDIO_IOC_START": "0x6f410005U", "OK_AUDIO_IOC_GET_STATUS": "0x6f410006U",
    "OK_AUDIO_IOC_DRAIN": "0x6f410007U", "OK_AUDIO_IOC_DROP": "0x6f410008U",
    "OK_AUDIO_IOC_RELEASE": "0x6f410009U", "OK_AUDIO_IOC_SESSION": "0x6f41000aU",
}
NATIVE_AUDIO_RECORDS = {
    "ok_audio_info": "{ uint32_t size; uint32_t version; uint64_t session; uint32_t active; "
                     "uint32_t format; uint32_t rate; uint32_t channels; uint32_t period_frames; "
                     "uint32_t periods; uint32_t target; uint32_t refill; char name[48]; uint32_t reserved[2]; }",
    "ok_audio_session": "{ uint32_t size; uint32_t version; uint64_t generation; uint32_t active; uint32_t reserved; }",
    "ok_audio_lease": "{ uint32_t size; uint32_t version; uint64_t session; uint64_t generation; uint32_t reserved[2]; }",
    "ok_audio_config": "{ uint32_t size; uint32_t version; uint64_t session; uint64_t generation; uint32_t format; "
                       "uint32_t rate; uint32_t channels; uint32_t period_frames; uint32_t periods; uint32_t reserved; }",
    "ok_audio_status": "{ uint32_t size; uint32_t version; uint64_t session; uint64_t generation; uint64_t epoch; "
                       "uint64_t submitted_frames; uint64_t completed_frames; uint64_t discarded_frames; "
                       "uint64_t underruns; uint64_t missed_refills; uint64_t timestamp_ns; uint32_t state; "
                       "uint32_t queued_periods; uint32_t available_periods; uint32_t latency_frames; "
                       "uint32_t error; uint32_t flags; }",
}


def validate_native_audio_profile(headers: Path) -> None:
    """Require the playback publication and the matching fixed-width mixer interface."""
    for name in NATIVE_AUDIO_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK audio header missing: " + name)
    device = shared_file_contract_code((headers / "ok/audio/device.hpp").read_text())
    interface = re.findall(r'constexpr\s+std::string_view\s+playback_interface\{"([^"]+)"\};', device)
    if interface != [NATIVE_AUDIO_PROFILE] or "class PlaybackDevice" not in device:
        raise ValueError("kernel SDK audio playback interface mismatch")
    compact = " ".join(device.split())
    for declaration in ("constexpr u32 position_uncertain = 1;", "constexpr u32 position_underrun = 2;",
                        "enum class Outcome : u32 { consumed, underrun, lost, missed_refill, };",
                        "struct Position { u64 submitted; u64 completed; u64 timestamp_ns; u32 available; "
                        "u32 latency_frames; u32 flags{}; };"):
        if compact.count(declaration) != 1:
            raise ValueError("kernel SDK audio completion contract mismatch")
    abi = (headers / "ok/core/module_abi.hpp").read_text()
    classes = re.findall(r'enum class ModuleDeviceClass\s*:\s*u8\s*\{([^{}]+)\}', abi)
    if len(classes) != 1 or re.findall(r'\w+', classes[0]) != [
            "generic", "entropy", "block", "network", "display", "input", "audio"]:
        raise ValueError("kernel SDK audio device class mismatch")
    code, directives = uapi_contract_directives(headers / "ok/uapi/audio.h", "OK_UAPI_AUDIO_H",
                                                ["#ifndef OK_UAPI_AUDIO_H", "#endif"], "audio")
    require_uapi_defines(directives, NATIVE_AUDIO_DEFINES, "audio")
    require_uapi_records(code, NATIVE_AUDIO_RECORDS, "audio")


def validate_native_tty_profile(headers: Path) -> None:
    """Admit the bounded N_TTY terminal set: the console and eight PTY slaves."""
    for name in NATIVE_TTY_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native TTY header missing: " + name)
    source = (headers / NATIVE_TTY_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError("kernel SDK native TTY profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_tty_profile = "bootcpu-ntty-template-console-pts8-devfs-ptmx-tty-console-v1";',
        'inline constexpr u32 native_tty_version = 1;',
        'inline constexpr u32 native_tty_module_abi = 104;',
        'inline constexpr u32 native_tty_serialized_boot_cpu = 1;',
        'inline constexpr u32 native_tty_terminal_capacity = 9;',
        'inline constexpr u32 native_tty_pts_capacity = 8;',
        'inline constexpr u32 native_tty_pts_major = 136;',
        'inline constexpr u32 native_tty_read_capacity = 4096;',
        'inline constexpr u32 native_tty_echo_capacity = 512;',
        'inline constexpr u32 native_tty_master_queue_capacity = 4096;',
        'inline constexpr u32 native_tty_signal_outbox_capacity = 8;',
        'inline constexpr u32 native_tty_console_write_limit = 65536;',
        'inline constexpr u32 native_tty_native_termios_bytes = 36;',
        'inline constexpr u32 native_tty_native_nccs = 19;',
        'inline constexpr u32 native_tty_winsize_bytes = 8;',
        'inline constexpr u32 native_tty_linux_codec_revision = 3;',
        'inline constexpr u32 native_tty_canonical = 1;',
        'inline constexpr u32 native_tty_echo = 1;',
        'inline constexpr u32 native_tty_isig = 1;',
        'inline constexpr u32 native_tty_opost = 1;',
        'inline constexpr u32 native_tty_iutf8 = 1;',
        'inline constexpr u32 native_tty_vmin_vtime = 1;',
        'inline constexpr u32 native_tty_pty_vtime = 1;',
        'inline constexpr u32 native_tty_pty_ixon = 1;',
        'inline constexpr u32 native_tty_console_compat_default = 1;',
        'inline constexpr u32 native_tty_console_vtime = 0;',
        'inline constexpr u32 native_tty_console_vhangup = 0;',
        'inline constexpr u32 native_tty_console_ixon = 0;',
        'inline constexpr u32 native_tty_parity = 0;',
        'inline constexpr u32 native_tty_ixany_ixoff = 0;',
        'inline constexpr u32 native_tty_imaxbel = 0;',
        'inline constexpr u32 native_tty_case_mapping = 0;',
        'inline constexpr u32 native_tty_vdiscard = 0;',
        'inline constexpr u32 native_tty_baud_reprogramming = 0;',
        'inline constexpr u32 native_tty_dev_tty = 1;',
        'inline constexpr u32 native_tty_dev_console = 1;',
        'inline constexpr u32 native_tty_dev_ptmx = 1;',
        'inline constexpr u32 native_tty_pts_mode = 0620;',
        'inline constexpr u32 native_tty_pts_owner_opener = 1;',
        'inline constexpr u32 native_tty_grantpt_noop = 1;',
        'inline constexpr u32 native_tty_locked_listed = 1;',
        'inline constexpr u32 native_tty_separate_devpts_mount = 0;',
        'inline constexpr u32 native_tty_stat_rdev_linux = 1;',
        'inline constexpr u32 native_tty_stat_rdev_native = 0;',
        'inline constexpr u32 native_tty_tiocgptpeer = 0;',
        'inline constexpr u32 native_tty_packet_mode = 0;',
        'inline constexpr u32 native_tty_tiocsti = 0;',
        'inline constexpr u32 native_tty_termios2 = 0;',
        'inline constexpr u32 native_tty_smp = 0;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native TTY profile mismatch")
    validate_module_abi(headers / "ok/core/module.hpp")
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    _, directives = uapi_contract_directives(headers / "ok/uapi/syscall.h", "OK_UAPI_SYSCALL_H",
                                             ["#ifndef OK_UAPI_SYSCALL_H", "#endif"], "native TTY")
    require_uapi_defines(directives, NATIVE_TTY_DEFINES, "native TTY")
    code, directives = uapi_contract_directives(
        headers / "ok/uapi/termios.h", "OK_UAPI_TERMIOS_H",
        ["#ifndef OK_UAPI_TERMIOS_H", "#ifdef __cplusplus", "#else", "#endif", "#endif"], "native termios")
    require_uapi_defines(directives, NATIVE_TERMIOS_DEFINES, "native termios")
    require_uapi_records(code, NATIVE_TERMIOS_RECORDS, "native termios")
    validate_native_pty_profile(headers)
    validate_native_console_control_profile(headers)


NATIVE_PROCESS_JOBS_PROFILE = "creator-fd-fork-seal-empty-poll-v1"
NATIVE_PROCESS_JOBS_HEADER = "ok/user/native_process_jobs_profile.hpp"
NATIVE_PROCESS_JOBS_CALLS = {"job_create": 1037, "job_fork": 1038, "job_signal": 1039, "job_query": 1040}


def validate_native_process_jobs_profile(headers: Path) -> None:
    """Keep both syscall tables, the native record and the advertised limits together."""
    for name in (NATIVE_PROCESS_JOBS_HEADER, "ok/sched/process_jobs.hpp", "ok/sched/task_table.hpp",
                 "ok/syscall/syscall.hpp", "ok/uapi/syscall.h"):
        if not (headers / name).is_file():
            raise ValueError("kernel SDK process jobs header missing: " + name)
    source = (headers / NATIVE_PROCESS_JOBS_HEADER).read_text()
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    if lines != [
        '#pragma once', '#include "ok/core/types.hpp"', '#include <string_view>', 'namespace ok::user', '{',
        f'inline constexpr std::string_view native_process_jobs_profile = "{NATIVE_PROCESS_JOBS_PROFILE}";',
        'inline constexpr u32 native_process_jobs_version = 1;',
        'inline constexpr u32 native_process_jobs_module_abi = 104;',
        'inline constexpr u32 native_process_jobs_capacity = 64;',
        'inline constexpr u32 native_process_jobs_depth = 1;',
        'inline constexpr u32 native_process_jobs_process_capacity = 1024;',
        'inline constexpr u32 native_process_jobs_info_bytes = 8;',
        'inline constexpr u32 native_process_jobs_delivery_budget = 8;',
        '} // namespace ok::user',
    ]:
        raise ValueError("kernel SDK native process jobs profile mismatch")
    jobs = shared_file_contract_code((headers / "ok/sched/process_jobs.hpp").read_text(), preserve_strings=False)
    tasks = shared_file_contract_code((headers / "ok/sched/task_table.hpp").read_text(), preserve_strings=False)
    for code, name, field in ((jobs, "max_process_jobs", "capacity"),
                              (jobs, "max_job_depth", "depth"),
                              (jobs, "job_signal_budget", "delivery_budget"),
                              (tasks, "max_processes", "process_capacity")):
        values = re.findall(rf"(?m)^\s*inline\s+constexpr\s+usize\s+{name}\s*=\s*([0-9]+)\s*;", code)
        if len(values) != 1 or f"inline constexpr u32 native_process_jobs_{field} = {values[0]};" not in lines:
            raise ValueError("kernel SDK process jobs scheduler limit mismatch: " + name)
    code, directives = uapi_contract_directives(headers / "ok/uapi/syscall.h", "OK_UAPI_SYSCALL_H",
                                                ["#ifndef OK_UAPI_SYSCALL_H", "#endif"], "process jobs")
    defines = {"OK_SYS_" + name.upper(): str(value) + "ULL" for name, value in NATIVE_PROCESS_JOBS_CALLS.items()}
    require_uapi_defines(directives, {**defines, "OK_NATIVE_PROCESS_JOBS_VERSION": "1U",
                                     "OK_JOB_KILL_ON_CLOSE": "1U", "OK_JOB_SEALED": "2U",
                                     "OK_JOB_SENDING": "4U"}, "process jobs")
    require_uapi_records(code, {"ok_job_info": "{ uint32_t live; uint32_t flags; }"}, "process jobs")
    table = shared_file_contract_code((headers / "ok/syscall/syscall.hpp").read_text())
    for name, number in NATIVE_PROCESS_JOBS_CALLS.items():
        if re.findall(r"(?m)^\s*" + name + r"\s*=\s*([^,]+),", table) != [str(number)]:
            raise ValueError("kernel SDK process jobs syscall mismatch: " + name)


NATIVE_JOB_CONTROL_PROFILE = "bootcpu-overlay-stop-cont-wuntraced-wcontinued-pgrp-wait-nocldstop-owed-kernel-v1"
NATIVE_JOB_CONTROL_PROFILE_HEADER = "ok/user/native_job_control_profile.hpp"
NATIVE_JOB_CONTROL_HEADERS = (
    NATIVE_JOB_CONTROL_PROFILE_HEADER, "ok/sched/job_control.hpp", "ok/sched/child_exit.hpp",
    "ok/sched/pending_signals.hpp", "ok/sched/process.hpp", "ok/sched/scheduler.hpp",
    "ok/user/job_control_signals.hpp", "ok/user/native_signal_action.hpp",
    "ok/uapi/job_control.h", "ok/uapi/signal.h", "ok/uapi/syscall.h",
    "ok/core/module.hpp", "ok/core/types.hpp",
)
NATIVE_JOB_CONTROL_DEFINES = {
    "OK_SIGHUP": "1", "OK_SIGINT": "2", "OK_SIGQUIT": "3", "OK_SIGCHLD": "17",
    "OK_SIGCONT": "18", "OK_SIGSTOP": "19", "OK_SIGTSTP": "20", "OK_SIGTTIN": "21",
    "OK_SIGTTOU": "22", "OK_SIGWINCH": "28", "OK_SIG_DFL": "0", "OK_SIG_IGN": "1",
    "OK_NATIVE_SIGNAL_ACTION_VERSION": "1", "OK_WNOHANG": "1", "OK_WUNTRACED": "2",
    "OK_WCONTINUED": "8",
}
NATIVE_JOB_CONTROL_RECORDS = {"ok_sigaction": "{ uint64_t handler; uint64_t flags; uint64_t mask; }"}


def validate_native_job_control_profile(headers: Path) -> None:
    """Admit serialized stop/continue, stop and continue waits and SIG_DFL/SIG_IGN native dispositions."""
    for name in NATIVE_JOB_CONTROL_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native job control header missing: " + name)
    source = (headers / NATIVE_JOB_CONTROL_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in (chr(92), "??", "%:"))):
        raise ValueError("kernel SDK native job control profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = [
        '#pragma once',
        '#include "ok/core/types.hpp"',
        '#include <string_view>',
        'namespace ok::user',
        '{',
        'inline constexpr std::string_view native_job_control_profile = "bootcpu-overlay-stop-cont-wuntraced-wcontinued-pgrp-wait-nocldstop-owed-kernel-v1";',
        'inline constexpr u32 native_job_control_version = 1;',
        'inline constexpr u32 native_job_control_module_abi = 104;',
        'inline constexpr u32 native_job_control_serialized_boot_cpu = 1;',
        'inline constexpr u32 native_job_control_process_capacity = 1024;',
        'inline constexpr u32 native_job_control_signal_max = 64;',
        'inline constexpr u32 native_job_control_owed_kernel_records = 1024;',
        'inline constexpr u32 native_job_control_sigaction_bytes = 24;',
        'inline constexpr u32 native_job_control_cld_stopped = 5;',
        'inline constexpr u32 native_job_control_cld_continued = 6;',
        'inline constexpr u32 native_job_control_stop_overlay = 1;',
        'inline constexpr u32 native_job_control_wait_untraced = 1;',
        'inline constexpr u32 native_job_control_wait_continued = 1;',
        'inline constexpr u32 native_job_control_group_wait = 1;',
        'inline constexpr u32 native_job_control_waitid_pgid = 1;',
        'inline constexpr u32 native_job_control_nowait = 1;',
        'inline constexpr u32 native_job_control_waitid_profiles = 10;',
        'inline constexpr u32 native_job_control_nocldstop = 1;',
        'inline constexpr u32 native_job_control_orphaned_stop_discard = 1;',
        'inline constexpr u32 native_job_control_orphan_hangup = 1;',
        'inline constexpr u32 native_job_control_same_session_continue = 1;',
        'inline constexpr u32 native_job_control_native_dfl_ign = 1;',
        'inline constexpr u32 native_job_control_init_protection = 1;',
        'inline constexpr u32 native_job_control_owed_kernel_signals = 1;',
        'inline constexpr u32 native_job_control_native_handlers = 0;',
        'inline constexpr u32 native_job_control_native_masks = 0;',
        'inline constexpr u32 native_job_control_native_child_sigchld = 0;',
        'inline constexpr u32 native_job_control_broadcast = 0;',
        'inline constexpr u32 native_job_control_ptrace = 0;',
        'inline constexpr u32 native_job_control_core_dump = 0;',
        'inline constexpr u32 native_job_control_smp = 0;',
        '} // namespace ok::user',
    ]
    if lines != expected:
        raise ValueError("kernel SDK native job control profile mismatch")
    validate_module_abi(headers / "ok/core/module.hpp")
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    _, directives = uapi_contract_directives(headers / "ok/uapi/syscall.h", "OK_UAPI_SYSCALL_H",
                                             ["#ifndef OK_UAPI_SYSCALL_H", "#endif"], "native job control")
    require_uapi_defines(directives, {"OK_NATIVE_JOB_CONTROL_VERSION": "1"}, "native job control")
    code, directives = uapi_contract_directives(headers / "ok/uapi/job_control.h", "OK_UAPI_JOB_CONTROL_H",
                                                ["#ifndef OK_UAPI_JOB_CONTROL_H", "#endif"], "native job control")
    require_uapi_defines(directives, NATIVE_JOB_CONTROL_DEFINES, "native job control")
    require_uapi_records(code, NATIVE_JOB_CONTROL_RECORDS, "native job control")
    validate_native_termination_profile(headers)
    validate_native_group_signal_profile(headers)


NATIVE_METADATA_PROFILE = "checked-mode-root-owner-u32-v1"
NATIVE_METADATA_PROFILE_HEADER = "ok/user/native_metadata_profile.hpp"
NATIVE_METADATA_HEADERS = (NATIVE_METADATA_PROFILE_HEADER, "ok/user/native_metadata.hpp",
                           "ok/fs/mode_change.hpp", "ok/fs/vfs.hpp", "ok/posix/posix.hpp",
                           "ok/syscall/linux.hpp", "ok/syscall/syscall.hpp", "ok/uapi/syscall.h",
                           "ok/core/types.hpp", "ok/core/module.hpp")
NATIVE_METADATA_DEFINES = {
    "OK_NATIVE_METADATA_VERSION": "1", "OK_SYS_CHMOD": "90ULL", "OK_SYS_FCHMOD": "91ULL",
    "OK_SYS_CHOWN": "92ULL", "OK_SYS_FCHOWN": "93ULL", "OK_SYS_FCHOWNAT": "260ULL",
    "OK_SYS_FCHMODAT": "268ULL", "OK_AT_EMPTY_PATH": "0x1000U", "OK_AT_SYMLINK_NOFOLLOW": "0x0100U",
}


def validate_native_metadata_profile(headers: Path) -> None:
    """Require the checked provider-result boundary, not a hardware claim."""
    for name in NATIVE_METADATA_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native metadata header missing: " + name)
    source = (headers / NATIVE_METADATA_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            any(token in source for token in ('\\', '??', '%:'))):
        raise ValueError("kernel SDK native metadata profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::user", "{",
                'inline constexpr std::string_view native_metadata_profile = "checked-mode-root-owner-u32-v1";',
                "inline constexpr u32 native_metadata_version = 1;",
                "inline constexpr u32 native_metadata_module_abi = 104;", "} // namespace ok::user"]
    if lines != expected:
        raise ValueError("kernel SDK native metadata profile mismatch")
    validate_module_abi(headers / "ok/core/module.hpp")
    validate_native_credentials_profile(headers)
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    source = (headers / "ok/uapi/syscall.h").read_text()
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in NATIVE_METADATA_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK native metadata UAPI mismatch: " + name)


NATIVE_POWER_PROFILE = "original-init-scalar-prepare-queued-commit-v1"
NATIVE_POWER_PROFILE_HEADER = "ok/user/native_power_profile.hpp"
NATIVE_POWER_HEADERS = (NATIVE_POWER_PROFILE_HEADER, "ok/uapi/syscall.h", "ok/core/types.hpp")
NATIVE_POWER_DEFINES = {
    "OK_NATIVE_POWER_VERSION": "1", "OK_POWER_TOKEN_MAX": "0x3fffffffU",
    "OK_POWER_HALT": "1U", "OK_POWER_REBOOT": "2U", "OK_POWER_POWEROFF": "3U",
    "OK_SYS_POWER_PREPARE": "1032ULL", "OK_SYS_POWER_COMMIT": "1033ULL",
}


# The platform backends of src/arch/terminal_power.cpp: compiled in on every
# profile, active when boot discovery (src/arch/platform_power.cpp) finds the
# firmware-described control, refused by PREPARE otherwise.
PLATFORM_POWEROFF_BACKENDS = {
    "i386": "x86-acpi-pm1-s5-v1", "x86_64": "x86-acpi-pm1-s5-v1",
    "aarch64": "arm-psci-system-off-v1", "arm32": "arm-psci-system-off-v1",
    "rv64": "fdt-syscon-poweroff-v1", "rv32": "fdt-syscon-poweroff-v1", "loongarch64": "fdt-syscon-poweroff-v1",
    "mips": "malta-piix4-pm-s5-v1", "mips64": "malta-piix4-pm-s5-v1", "ppc": "e500-gpio-poweroff-v1",
}
PLATFORM_REBOOT_BACKENDS = {
    "i386": "x86-acpi-reset-8042-v1", "x86_64": "x86-acpi-reset-8042-v1",
    "aarch64": "arm-psci-system-reset-v1", "arm32": "arm-psci-system-reset-v1",
    "rv64": "fdt-syscon-reboot-v1", "rv32": "fdt-syscon-reboot-v1", "loongarch64": "fdt-syscon-reboot-v1",
    "mips": "malta-fpga-softres-v1", "mips64": "malta-fpga-softres-v1", "ppc": "e500-guts-rstcr-v1",
}


def terminal_reboot_backend(arch: str, defines: list[str], cxxflags: list[str] = (),
                            asflags: list[str] = ()) -> str:
    """Admit an explicit machine policy; controller readiness is not discovery."""
    name = "OK_NATIVE_PC8042_REBOOT"
    selected = [value for value in defines if re.match(r"\s*" + name + r"(?:\s|=|\(|$)", value)]
    if selected and (selected != [name + "=1"] or arch != "x86_64"):
        raise ValueError("PC/8042 reboot requires one canonical x86_64 policy definition")
    for flags in (cxxflags, asflags):
        tokens = []
        for flag in flags:
            for token in shlex.split(flag):
                tokens.extend(token[4:].split(",") if token.startswith("-Wp,") else [token])
        for index, token in enumerate(tokens):
            value = tokens[index + 1] if token in ("-D", "-U") and index + 1 < len(tokens) else token[2:] if token.startswith(("-D", "-U")) else ""
            if re.match(r"\s*" + name + r"(?:\s|=|\(|$)", value):
                raise ValueError("PC/8042 reboot compiler overrides must use canonical defines")
    return "x86_64-pc-8042-v1" if selected else PLATFORM_REBOOT_BACKENDS.get(arch, "unsupported")


def terminal_poweroff_backend(arch: str, defines: list[str], cxxflags: list[str] = (),
                            asflags: list[str] = ()) -> str:
    """Admit an explicit PM policy; this metadata does not establish PCI discovery."""
    name = "OK_NATIVE_QEMU_PIIX4_POWEROFF"
    def names_backend(value: str) -> bool:
        identifier = re.match(r"\s*([A-Za-z_][A-Za-z_0-9]*)", value)
        return bool(identifier and identifier[1] == name)
    selected = [value for value in defines if names_backend(value)]
    if selected and (selected != [name + "=1"] or arch != "x86_64"):
        raise ValueError("QEMU PIIX4 PM poweroff requires one canonical x86_64 policy definition")
    for flags in (cxxflags, asflags):
        tokens = []
        for flag in flags:
            for token in shlex.split(flag):
                tokens.extend(token[4:].split(",") if token.startswith("-Wp,") else [token])
        for index, token in enumerate(tokens):
            value = tokens[index + 1] if token in ("-D", "-U") and index + 1 < len(tokens) else token[2:] if token.startswith(("-D", "-U")) else ""
            if names_backend(value):
                raise ValueError("QEMU PIIX4 PM poweroff compiler overrides must use canonical defines")
    return "x86_64-qemu-piix4-pm-v1" if selected else PLATFORM_POWEROFF_BACKENDS.get(arch, "unsupported")


def validate_native_power_profile(headers: Path) -> None:
    """Require scalar selectors and queued commit; this is not backend support."""
    for name in NATIVE_POWER_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native power header missing: " + name)
    source = (headers / NATIVE_POWER_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            "\\" in source or "??" in source):
        raise ValueError("kernel SDK native power profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::user", "{",
                'inline constexpr std::string_view native_power_profile = "original-init-scalar-prepare-queued-commit-v1";',
                "inline constexpr u32 native_power_version = 1;",
                "inline constexpr u32 native_power_token_limit = 0x3fffffff;", "} // namespace ok::user"]
    if lines != expected:
        raise ValueError("kernel SDK native power profile mismatch")
    validate_native_console_input_profile(headers)
    validate_uapi_version(headers / "ok/uapi/syscall.h")
    source = (headers / "ok/uapi/syscall.h").read_text()
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: re.sub(r"[^\n]", " ", m.group()), source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in NATIVE_POWER_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK native power UAPI mismatch: " + name)


def validate_native_persistent_sync_profile(headers: Path) -> None:
    """Admit the exact opt-in retained mounted-provider/device-FLUSH boundary."""
    for name in NATIVE_PERSISTENT_SYNC_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK persistent sync header missing: " + name)
    source = (headers / NATIVE_PERSISTENT_SYNC_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            "\\" in source or "??" in source):
        raise ValueError("kernel SDK persistent sync profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::fs", "{",
                'inline constexpr std::string_view native_persistent_sync_profile = "retained-linked-mounted-ordered-journal-device-flush-v1";',
                "inline constexpr u32 native_persistent_sync_version = 1;", "} // namespace ok::fs"]
    if lines != expected:
        raise ValueError("kernel SDK persistent sync profile mismatch")
    validate_native_console_input_profile(headers)
    source = (headers / "ok/uapi/syscall.h").read_text()
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: re.sub(r"[^\n]", " ", m.group()), source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in (("OK_NATIVE_PERSISTENT_SYNC_VERSION", "1"), ("OK_SYS_SYNC_PERSISTENT", "1031ULL")):
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK persistent sync UAPI mismatch: " + name)


def validate_native_console_input_profile(headers: Path) -> None:
    """Require the canonical default-closed lease declaration and fixed native calls."""
    for name in NATIVE_CONSOLE_INPUT_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK console input header missing: " + name)
    source = (headers / NATIVE_CONSOLE_INPUT_PROFILE_HEADER).read_text()
    if (not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source) or
            "\\" in source or "??" in source):
        raise ValueError("kernel SDK console input profile requires canonical ASCII lines")
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::sched", "{",
                'inline constexpr std::string_view native_console_input_profile = "pid1-issued-epoch-fork-exec-leader-revoke-ntty-compat-default-v2";',
                "inline constexpr u32 native_console_epoch_limit = 0x3fffffff;", "} // namespace ok::sched"]
    if lines != expected:
        raise ValueError("kernel SDK console input profile mismatch")
    # This independently rejects conditional UAPI impersonations and altered guards.
    validate_native_credentials_profile(headers)
    source = (headers / "ok/uapi/syscall.h").read_text()
    if not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source):
        raise ValueError("kernel SDK console input UAPI requires canonical ASCII lines")
    source = re.sub(r"/\*.*?\*/|//[^\n]*",
                    lambda match: re.sub(r"[^\n]", " ", match.group()), source, flags=re.DOTALL)
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for name, value in NATIVE_CONSOLE_INPUT_DEFINES.items():
        definitions = [line for line in directives if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK console input UAPI mismatch: " + name)


BOOT_ARCHIVE_DIRECTORY_PROFILE = "root-owned-ram-exact-sticky-sgid-v1"
BOOT_ARCHIVE_DIRECTORY_PROFILE_HEADER = "ok/fs/archive_directory_profile.hpp"
BOOT_ARCHIVE_DIRECTORY_PROFILE_HEADERS = (
    BOOT_ARCHIVE_DIRECTORY_PROFILE_HEADER, "ok/fs/archive.hpp", "ok/fs/vfs.hpp",
    "ok/core/types.hpp",
)


def validate_boot_archive_directory_profile(headers: Path) -> None:
    """Require the exact bounded RAM-directory mode capability declaration."""
    for name in BOOT_ARCHIVE_DIRECTORY_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK boot archive directory header missing: " + name)
    source = (headers / BOOT_ARCHIVE_DIRECTORY_PROFILE_HEADER).read_text()
    if not source.isascii() or any(ord(c) < 32 and c not in "\t\n" for c in source):
        raise ValueError("kernel SDK boot archive directory profile requires ASCII source lines")
    if "\\" in source or "??" in source:
        raise ValueError("kernel SDK boot archive directory profile rejects line splicing")
    # Admit this canonical header verbatim; regex comment removal can alter
    # string literals or join distinct preprocessing tokens.
    lines = [" ".join(line.split()) for line in source.split("\n") if line.strip()]
    expected = ["#pragma once", '#include "ok/core/types.hpp"', "#include <string_view>",
                "namespace ok::fs", "{",
                'inline constexpr std::string_view boot_archive_directory_profile = "root-owned-ram-exact-sticky-sgid-v1";',
                "inline constexpr u32 boot_archive_directory_mode_mask = 03777;",
                "inline constexpr u32 boot_archive_regular_mode_mask = 0777;", "} // namespace ok::fs"]
    if lines != expected:
        raise ValueError("kernel SDK boot archive directory profile mismatch")


NATIVE_CREDENTIALS_PROFILE = "bootcpu-single-live-thread-real-effective-saved-v1"
NATIVE_CREDENTIALS_HEADERS = (
    "ok/uapi/syscall.h", "ok/user/native_credentials.hpp",
    "ok/user/credential_change.hpp", "ok/user/linux_credentials.hpp",
    "ok/sched/scheduler.hpp",
)
NATIVE_CREDENTIALS_DEFINES = {
    "OK_NATIVE_CREDENTIALS_VERSION": "1", "OK_SYS_SETUID": "105ULL",
    "OK_SYS_SETGID": "106ULL", "OK_SYS_SETREUID": "113ULL",
    "OK_SYS_SETREGID": "114ULL", "OK_SYS_SETRESUID": "117ULL",
    "OK_SYS_GETRESUID": "118ULL", "OK_SYS_SETRESGID": "119ULL",
    "OK_SYS_GETRESGID": "120ULL", "OK_ID_UNCHANGED": "UINT32_C(0xffffffff)",
}


def validate_native_credentials_profile(headers: Path) -> None:
    """Require an unconditional fixed-width additive native credential UAPI."""
    for name in NATIVE_CREDENTIALS_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("kernel SDK native credentials header missing: " + name)
    source = (headers / "ok/uapi/syscall.h").read_text()
    if "\\" in source or "??" in source:
        raise ValueError("kernel SDK native credentials UAPI rejects line splicing")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.DOTALL)
    # This C UAPI has one include guard and no conditional feature sections.
    # Reject local directives, line splicing and literal impersonations.
    if any(token in source for token in ('\\', '"', "'", '%:', '??')):
        raise ValueError("kernel SDK native credentials UAPI has unsupported syntax")
    directives = [" ".join(line.split()) for line in source.splitlines()
                  if line.lstrip().startswith("#")]
    if (directives[:2] != ["#ifndef OK_UAPI_SYSCALL_H", "#define OK_UAPI_SYSCALL_H"] or
            not directives or directives[-1] != "#endif" or
            any(not (line.startswith("#define ") or line == "#include <stdint.h>")
                for line in directives[2:-1])):
        raise ValueError("kernel SDK native credentials UAPI must be unconditional")
    if [line for line in directives if re.match(r"#define OK_UAPI_SYSCALL_H(?:\s|\(|$)", line)] != ["#define OK_UAPI_SYSCALL_H"]:
        raise ValueError("kernel SDK native credentials UAPI redefines its guard")
    if any(re.match(r"#define UINT32_C(?:\s|\(|$)", line) for line in directives):
        raise ValueError("kernel SDK native credentials UAPI redefines UINT32_C")
    for name, value in NATIVE_CREDENTIALS_DEFINES.items():
        definitions = [line for line in directives
                       if re.match(r"#define " + re.escape(name) + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + value]:
            raise ValueError("kernel SDK native credentials UAPI mismatch: " + name)


def validate_native_termination_profile(headers: Path) -> None:
    """Pin the complete bounded C UAPI, including its unconditional definitions."""
    path = headers / "ok/uapi/signal.h"
    if not path.is_file():
        raise ValueError("kernel SDK native termination UAPI is missing")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.DOTALL)
    lines = [" ".join(line.split()) for line in source.splitlines() if line.strip()]
    expected = ["#ifndef OK_UAPI_SIGNAL_H", "#define OK_UAPI_SIGNAL_H",
                "#define OK_SIGKILL 9", "#define OK_SIGTERM 15",
                "#define OK_NATIVE_SIGNAL_MAX 64", "#define OK_NATIVE_TERMINATION_VERSION 1", "#endif"]
    if lines != expected:
        raise ValueError("kernel SDK native termination UAPI mismatch")


COMMON_HEADERS = (
    "ok/fs/ext4_mounted_common_profile.hpp",
    "ok/fs/ext4/mount.hpp",
    "ok/block/session_counters.hpp",
)


DIRECTORY_CREATE_PROFILE_HEADER = "ok/fs/ext4_directory_create_sdk_profile.hpp"
DIRECTORY_CREATE_PROFILE = "bounded-journalled-single-block-directory-create-ordered-free-init-v2"
DIRECTORY_CREATE_PROFILE_HEADERS = (
    DIRECTORY_CREATE_PROFILE_HEADER, "ok/fs/ext4/alloc.hpp", "ok/fs/ext4/txn.hpp",
    "ok/fs/ext4/mount.hpp", "ok/fs/ext4/dir.hpp", "ok/fs/ext4/journal.hpp", "ok/fs/ext4/recovery.hpp",
    "ok/fs/ext4/detail/mounted_startup_port.inc",
)


def validate_directory_create_profile(headers: Path) -> None:
    """Require the explicit bounded directory producer/consumer contract."""
    for name in DIRECTORY_CREATE_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 directory-create contract header is missing: " + name)
    source = shared_file_contract_code((headers / DIRECTORY_CREATE_PROFILE_HEADER).read_text())
    name = "ext4_directory_create_profile"
    pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
    if contract_declaration_values(source, name, pattern) != [DIRECTORY_CREATE_PROFILE]:
        raise ValueError("SDK104 directory-create profile mismatch")
    for name, kind, expected in (("ext4_directory_create_module_abi", "u32", "104"),
                                 ("ext4_directory_create_home_capacity", "usize", "8"),
                                 ("ext4_directory_create_owner_buffers", "usize", "9")):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 directory-create contract mismatch: " + name)


UNIX_PATHNAME_PROFILE_HEADER = "ok/sched/unix_pathname_sdk_profile.hpp"
UNIX_PATHNAME_PROFILE = "bootcpu-ram-pathname-stream-owned-queue-direct-v1"
UNIX_PATHNAME_PROFILE_HEADERS = (
    UNIX_PATHNAME_PROFILE_HEADER, "ok/sched/unix_rights.hpp", "ok/sched/resources.hpp",
    "ok/fs/vfs.hpp", "ok/abi/linux_unix_pathname.hpp", "ok/user/unix_pathname.hpp",
    "ok/user/unix_original_ofd.hpp", "ok/user/unix_pathname_operation.hpp",
)


def validate_unix_pathname_profile(headers: Path) -> None:
    for name in UNIX_PATHNAME_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 UNIX pathname contract header is missing: " + name)
    source = shared_file_contract_code((headers / UNIX_PATHNAME_PROFILE_HEADER).read_text())
    for name in ("native_unix_pathname_profile", "linux_unix_pathname_profile"):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [UNIX_PATHNAME_PROFILE]:
            raise ValueError("SDK104 UNIX pathname profile mismatch: " + name)
    for name, kind, expected in (("unix_pathname_module_abi", "u32", "104"),
            ("unix_pathname_endpoint_capacity", "usize", "512"),
            ("unix_pathname_backlog_capacity", "usize", "16"),
            ("unix_pathname_address_capacity", "usize", "110"),
            ("unix_pathname_text_capacity", "usize", "107"),
            ("unix_pathname_peer_credentials_bytes", "usize", "12")):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 UNIX pathname contract mismatch: " + name)


UDP_PROFILE_HEADER = "ok/net/native_udp_sdk_profile.hpp"
NATIVE_UDP_PROFILE = "bootcpu-static-peer-ipv4-polling-captured-connected-zero-send-v3"
LINUX_UDP_PROFILE = "bootcpu-static-peer-ipv4-captured-connected-zero-send-v3"
CONNECTED_UDP_PROFILE = "bounded-static-peer-association-zero-destination-output-v2"
UDP_PROFILE_HEADERS = (
    UDP_PROFILE_HEADER, "ok/net/wire.hpp", "ok/net/native_udp.hpp", "ok/net/native_udp_executor.hpp",
    "ok/net/native_udp_poll.hpp", "ok/net/native_udp_readiness_sequence.hpp",
    "ok/abi/linux_udp_address.hpp", "ok/abi/linux_udp_call.hpp", "ok/abi/linux_udp_data.hpp",
    "ok/abi/linux_udp_name_data.hpp", "ok/abi/linux_udp_connected_data.hpp",
)

SHARED_FILE_PROFILE_HEADER = "ok/user/native_shared_files_sdk_profile.hpp"
NATIVE_SHARED_FILE_PROFILE = "bootcpu-volatile-sealed-size-write-eager-pages-v3"
LINUX_SHARED_FILE_PROFILE = "bootcpu-volatile-sealed-size-write-eager-pages-v3"
SHARED_FILE_PROFILE_HEADERS = (
    SHARED_FILE_PROFILE_HEADER, "ok/user/native_shared_files.hpp",
    "ok/user/native_shared_file_handle.hpp", "ok/user/native_mapping_pages.hpp",
    "ok/user/native_page_pool.hpp", "ok/abi/linux_memfd.hpp",
)


FUTEX_WAKE_OPERATION_PROFILE_HEADER = "ok/user/native_futex_wake_operation_sdk_profile.hpp"
FUTEX_WAKE_OPERATION_PROFILE = "kernel-lock-atomic-word-two-key-private-anonymous-shared-signed-wrap-legacy-count-v2"
FUTEX_WAKE_OPERATION_PROFILE_HEADERS = (
    FUTEX_WAKE_OPERATION_PROFILE_HEADER, "ok/user/native_futex.hpp",
    "ok/abi/linux_futex_wake_operation.hpp", "ok/user/linux_bootstrap.hpp",
    "ok/user/native_mapping_pages.hpp", "ok/user/native_page_pool.hpp",
    "ok/sched/scheduler.hpp", "ok/sched/resources.hpp",
)


def validate_futex_wake_operation_profile(headers: Path) -> None:
    """Require the explicit atomic-word two-key contract, without claiming execution."""
    for name in FUTEX_WAKE_OPERATION_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 futex wake-operation contract header is missing: " + name)
    source = shared_file_contract_code((headers / FUTEX_WAKE_OPERATION_PROFILE_HEADER).read_text())
    for name in ("native_futex_wake_operation_profile", "linux_futex_wake_operation_profile"):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [FUTEX_WAKE_OPERATION_PROFILE]:
            raise ValueError("SDK104 futex wake-operation profile mismatch: " + name)
    for name, kind, expected in (
            ("native_futex_wake_operation_module_abi", "u32", "104"),
            ("native_futex_wake_operation_word_bits", "usize", "32"),
            ("native_futex_wake_operation_operand_bits", "usize", "12"),
            ("native_futex_wake_operation_shift_bits", "usize", "5"),
            ("native_futex_wake_operation_arithmetic_count", "usize", "5"),
            ("native_futex_wake_operation_comparison_count", "usize", "6"),
            ("native_futex_wake_operation_wake_passes", "usize", "2"),
            ("native_futex_wake_operation_key_domains", "usize", "2"),
            ("native_futex_wake_operation_nonpositive_wake_minimum", "usize", "1"),
            ("native_futex_wake_operation_smp_atomic", "u32", "1"),
            ("native_futex_wake_operation_file_backed", "u32", "0"),
            ("native_futex_wake_operation_cross_process_clone_vm", "u32", "0")):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 futex wake-operation contract mismatch: " + name)


FUTEX_REQUEUE_PROFILE_HEADER = "ok/user/native_futex_requeue_sdk_profile.hpp"
FUTEX_REQUEUE_PROFILE = "kernel-lock-atomic-compare-nonpi-read-keys-signed-counts-exact-origin-ticket-sequence-owned-transfer-v2"
FUTEX_REQUEUE_PROFILE_HEADERS = (
    FUTEX_REQUEUE_PROFILE_HEADER, "ok/user/native_futex.hpp", "ok/user/linux_bootstrap.hpp",
    "ok/user/native_page_pool.hpp", "ok/user/native_mapping_pages.hpp",
    "ok/sched/scheduler.hpp", "ok/sched/resources.hpp",
)


def validate_futex_requeue_profile(headers: Path) -> None:
    """Require the exact implemented source slice; metadata is not execution."""
    for name in FUTEX_REQUEUE_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 futex requeue contract header is missing: " + name)
    source = shared_file_contract_code((headers / FUTEX_REQUEUE_PROFILE_HEADER).read_text())
    for name in ("native_futex_requeue_profile", "linux_futex_requeue_profile"):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [FUTEX_REQUEUE_PROFILE]:
            raise ValueError("SDK104 futex requeue profile mismatch: " + name)
    for name, kind, expected in (
            ("native_futex_requeue_module_abi", "u32", "104"),
            ("native_futex_requeue_word_bits", "usize", "32"),
            ("native_futex_requeue_operation_count", "usize", "2"),
            ("native_futex_requeue_linux_operation", "usize", "3"),
            ("native_futex_cmp_requeue_linux_operation", "usize", "4"),
            ("native_futex_requeue_private_flag", "usize", "128"),
            ("native_futex_requeue_key_domains", "usize", "2"),
            ("native_futex_requeue_waiter_capacity", "usize", "1024"),
            ("native_futex_requeue_sequence_bits", "usize", "64"),
            ("native_futex_requeue_original_continuation_preserved", "u32", "1"),
            ("native_futex_requeue_same_key_sequence_preserved", "u32", "1"),
            ("native_futex_requeue_zero_wake_minimum", "u32", "0"),
            ("native_futex_requeue_signed_negative_counts_rejected", "u32", "1"),
            ("native_futex_requeue_transfer_pin_owners_retained", "u32", "1"),
            ("native_futex_requeue_smp_atomic", "u32", "1"),
            ("native_futex_requeue_priority_inheritance", "u32", "0"),
            ("native_futex_requeue_realtime_priority", "u32", "0"),
            ("native_futex_requeue_file_backed", "u32", "0"),
            ("native_futex_requeue_cross_process_clone_vm", "u32", "0"),
    ):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 futex requeue contract mismatch: " + name)


def shared_file_contract_code(source: str, preserve_strings: bool = True) -> str:
    """Read unconditional marker code, masking comments and C++ raw literals.

    The native marker headers are canonical, unconditional contracts. Do
    not infer a compiler's macro state or accept conditional marker headers.
    These headers use no physical line continuations. Refuse them rather than
    approximating C++ raw-string restoration of preprocessing transformations.
    """
    if re.search(r"\\[ \t]*\r?\n", source):
        raise ValueError("SDK104 contract markers cannot use physical line continuations")
    output: list[str] = []
    index = 0
    raw_start = re.compile(r'(?:u8|[uUL])?R"([^ ()\\\t\v\f\r\n]{0,16})\(')

    def mask(value: str) -> str:
        return re.sub(r"[^\n]", " ", value)

    while index < len(source):
        if source.startswith("//", index):
            end = source.find("\n", index)
            end = len(source) if end < 0 else end
            output.append(mask(source[index:end]))
            index = end
            continue
        if source.startswith("/*", index):
            end = source.find("*/", index + 2)
            if end < 0:
                raise ValueError("SDK104 contract has an unterminated comment")
            end += 2
            output.append(mask(source[index:end]))
            index = end
            continue
        boundary = index == 0 or not (source[index - 1].isalnum() or source[index - 1] == "_")
        raw = raw_start.match(source, index) if boundary else None
        if raw:
            end_token = ")" + raw[1] + '"'
            end = source.find(end_token, raw.end())
            if end < 0:
                raise ValueError("SDK104 contract has an unterminated raw string")
            end += len(end_token)
            output.append(mask(source[index:end]))
            index = end
            continue
        if source[index] in ('"', "'"):
            quote = source[index]
            end = index + 1
            while end < len(source) and source[end] != quote:
                if source[end] == "\n":
                    raise ValueError("SDK104 contract has an invalid multiline quoted literal")
                end += 2 if source[end] == "\\" else 1
            if end >= len(source):
                raise ValueError("SDK104 contract has an unterminated quoted literal")
            end += 1
            value = source[index:end]
            output.append(value if preserve_strings and quote == '"' else mask(value))
            index = end
            continue
        output.append(source[index])
        index += 1
    code = "".join(output)
    if re.search(r"^[ \t\v\f]*(?:#|%:)[ \t\v\f]*(?:if|ifdef|ifndef|elif|else|endif|define|undef)\b", code, re.MULTILINE):
        raise ValueError("SDK104 contract markers must be unconditional and free of local macros")
    return code


def contract_declaration_values(source: str, name: str, pattern: str) -> list[str]:
    """Require one canonical marker statement and bound its other permitted uses.

    These marker headers use their declared fields only in static assertions;
    the native module manifest also defaults its ABI member to the marker.
    Refuse every other marker-bearing statement instead of guessing arbitrary
    C++ declarator syntax from the punctuation immediately after a name.
    """
    matches = list(re.finditer(pattern, source, re.MULTILINE))
    if len(matches) != 1:
        return []
    code = shared_file_contract_code(source, preserve_strings=False)
    marker = re.escape(name)
    canonical = matches[0]
    covered_end = 0
    for statement in re.finditer(r"[^;]*;", code):
        covered_end = statement.end()
        value = statement[0][:-1]
        if not re.search(rf"\b{marker}\b", value):
            continue
        if statement.start() <= canonical.start() < statement.end():
            if len(re.findall(rf"\b{marker}\b", value)) != 1 or canonical.end() > statement.end():
                return []
            continue
        if re.match(r"^[ \t\r\n]*static_assert[ \t\r\n]*\(", value) and not re.search(
                r"\b(?:constexpr|extern|constinit)\b", value):
            continue
        if name == "kernel_module_abi_version" and re.fullmatch(
                r"[ \t\r\n]*u32[ \t]+abi_version[ \t]*\{[ \t]*kernel_module_abi_version[ \t]*\}[ \t\r\n]*", value):
            continue
        return []
    if re.search(rf"\b{marker}\b", code[covered_end:]):
        return []
    return [canonical[1]]


def validate_shared_file_profile(headers: Path) -> None:
    """Require exact typed declarations in the named bounded contract header."""
    for name in SHARED_FILE_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 shared-file contract header is missing: " + name)
    source = shared_file_contract_code((headers / SHARED_FILE_PROFILE_HEADER).read_text())
    for name, expected in (("native_shared_file_profile", NATIVE_SHARED_FILE_PROFILE),
                           ("linux_shared_file_profile", LINUX_SHARED_FILE_PROFILE)):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 shared-file profile mismatch: " + name)
    # Profile v3 has no fixed file or page-count bound; the pool's quotas apply.
    for name, kind, expected in (("native_shared_file_module_abi", "u32", "104"),
                                 ("native_shared_file_page_size", "usize", "4096"),
                                 ("native_shared_file_supported_seals", "u32", "15")):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 shared-file contract marker mismatch: " + name)


BOOT_ARCHIVE_RECEIPT_PREFIX = "[kernel-sdk] boot-archive-construction-v1 "


def construction_artifact(path: Path) -> dict:
    """Pin one resolved regular artifact; do not infer it from a file pattern."""
    path = path.resolve(strict=True)
    metadata = path.stat()
    if not stat.S_ISREG(metadata.st_mode):
        raise ValueError(f"SDK archive construction input is not regular: {path}")
    return {"path": str(path), "entry": {
        "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        "mode": oct(stat.S_IMODE(metadata.st_mode)),
    }}


def recheck_construction_inputs(receipt: dict) -> None:
    """Retain exact tools and ordered inputs across construction/publication."""
    for saved in [receipt["ar_tool"], *[row["object"] for row in receipt["members"]]]:
        if construction_artifact(Path(saved["path"])) != saved:
            raise ValueError(f"SDK boot archive construction input changed: {saved['path']}")


def construct_boot_archive(args: argparse.Namespace, stage: Path) -> dict:
    """Record the real ar invocation; its staged output path stays historical."""
    if not args.boot_object:
        raise ValueError("SDK boot archive requires explicit producing objects")
    cwd = Path.cwd().resolve()
    tool = construction_artifact(args.ar)
    members = [{"ordinal": ordinal, "object": construction_artifact(path)}
               for ordinal, path in enumerate(args.boot_object)]
    archive = stage.resolve() / "lib/libokernel_boot.a"
    if archive.exists():
        raise ValueError("SDK boot archive staging output already exists")
    argv = [tool["path"], "rcs", str(archive),
            *[row["object"]["path"] for row in members]]
    receipt = {"schema": 1, "kind": "sdk-boot-archive-construction-v1",
               "producer": "kernel", "arch": args.arch, "mode": args.mode,
               "cwd": str(cwd), "argv": argv, "ar_tool": tool, "members": members,
               "staging_directory": str(stage.resolve()),
               "published_sdk_directory": str(args.output.resolve())}
    subprocess.run(argv, cwd=cwd, check=True)
    recheck_construction_inputs(receipt)
    receipt["returncode"] = 0
    receipt["staged_archive"] = construction_artifact(archive)
    return receipt


def finish_boot_archive_receipt(receipt: dict, output: Path) -> dict:
    """Compare actual final publication without rewriting the producing argv."""
    if str(output.resolve()) != receipt["published_sdk_directory"]:
        raise ValueError("SDK boot archive publication directory changed")
    recheck_construction_inputs(receipt)
    published = construction_artifact(output / "lib/libokernel_boot.a")
    if published["entry"] != receipt["staged_archive"]["entry"]:
        raise ValueError("SDK boot archive changed during directory publication")
    return {**receipt, "published_archive": published,
            "publication": "atomic-sdk-directory-rename-v1"}


TCP_PROFILE_HEADER = "ok/net/native_tcp_sdk_profile.hpp"
NATIVE_TCP_PROFILE = "bootcpu-static-peer-ipv4-captured-nonblocking-immediate-v1"
LINUX_TCP_PROFILE = "bootcpu-direct-static-peer-ipv4-captured-nonblocking-immediate-v1"
NATIVE_TCP_ACCEPT_PROFILE = "bootcpu-explicit-ipv4-captured-nonblocking-reserved-accept-v1"
LINUX_TCP_ACCEPT_PROFILE = "bootcpu-direct-explicit-ipv4-captured-nonblocking-reserved-accept-v1"
TCP_PROFILE_HEADERS = (
    TCP_PROFILE_HEADER, "ok/net/tcp_wire.hpp", "ok/net/tcp_transport.hpp", "ok/net/tcp_executor.hpp",
    "ok/net/tcp_endpoints.hpp", "ok/net/tcp_stream_handle.hpp", "ok/net/native_tcp_stream.hpp",
    "ok/net/tcp_stream_wait.hpp", "ok/net/tcp_stream_checked.hpp", "ok/net/native_tcp_ethernet.hpp",
    "ok/abi/linux_tcp_data.hpp", "ok/abi/linux_tcp_accept_call.hpp",
    "ok/net/tcp_prepared_accept.hpp", "ok/net/tcp_accept_copied.hpp",
)

def validate_tcp_profile(headers: Path) -> None:
    """Require real typed declarations for bounded client and prepared accept profiles."""
    for name in TCP_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 TCP contract header is missing: " + name)
    source = shared_file_contract_code((headers / TCP_PROFILE_HEADER).read_text())
    for name, expected in (("native_tcp_profile", NATIVE_TCP_PROFILE),
                           ("linux_tcp_profile", LINUX_TCP_PROFILE),
                           ("native_tcp_accept_profile", NATIVE_TCP_ACCEPT_PROFILE),
                           ("linux_tcp_accept_profile", LINUX_TCP_ACCEPT_PROFILE)):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 TCP profile mismatch: " + name)
    for name, expected in (("native_tcp_module_abi", "104"), ("native_tcp_stream_capacity", "192"),
                           ("native_tcp_connection_capacity", "160"), ("native_tcp_listener_capacity", "32"),
                           ("native_tcp_backlog_capacity", "64"), ("native_tcp_send_capacity", "16384"),
                           ("native_tcp_receive_capacity", "16384"), ("native_tcp_segment_capacity", "1460"),
                           ("native_tcp_poll_budget", "8")):
        kind = "u32" if name == "native_tcp_module_abi" else "usize"
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 TCP contract marker mismatch: " + name)


def validate_udp_profile(headers: Path) -> None:
    """Require the existing bounded UDP values as actual typed declarations."""
    for name in UDP_PROFILE_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 UDP contract header is missing: " + name)
    source = shared_file_contract_code((headers / UDP_PROFILE_HEADER).read_text())
    for name, expected in (("native_udp_profile", NATIVE_UDP_PROFILE),
                           ("linux_udp_profile", LINUX_UDP_PROFILE),
                           ("native_udp_connected_profile", CONNECTED_UDP_PROFILE)):
        pattern = rf'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+{name}[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 UDP profile mismatch: " + name)
    for name, expected in (("native_udp_module_abi", "104"), ("native_udp_socket_capacity", "16"),
                           ("native_udp_queue_capacity", "2"), ("native_udp_datagram_capacity", "1472"),
                           ("native_udp_frame_capacity", "1514")):
        kind = "u32" if name == "native_udp_module_abi" else "usize"
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+{kind}[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 UDP contract marker mismatch: " + name)


def validate_common_profile(headers: Path) -> None:
    """Require actual typed declarations for the preserved ext4 common profile."""
    for name in COMMON_HEADERS:
        if not (headers / name).is_file():
            raise ValueError("SDK104 common-opening header is missing: " + name)
    source = shared_file_contract_code((headers / COMMON_HEADERS[0]).read_text())
    pattern = r'^[ \t]*inline[ \t]+constexpr[ \t]+std::string_view[ \t]+ext4_common_opening_profile[ \t]*=[ \t]*"([^"\n]+)"[ \t]*;[ \t]*$'
    if contract_declaration_values(source, "ext4_common_opening_profile", pattern) != [COMMON_PROFILE]:
        raise ValueError("SDK104 common-opening profile declaration mismatch")
    for name, expected in (("ext4_common_module_abi", "104"), ("ext4_common_session_counter_bits", "64")):
        pattern = rf"^[ \t]*inline[ \t]+constexpr[ \t]+u32[ \t]+{name}[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
        if contract_declaration_values(source, name, pattern) != [expected]:
            raise ValueError("SDK104 common-opening contract mismatch: " + name)


def validate_image(arch: str, image_format: str, payload: bytes) -> None:
    """Check the boot contract independently of the OS SDK consumer."""
    if image_format not in {"bios-disk", "elf", "linux-image", "arm32-linux-image"}:
        raise ValueError(f"unsupported kernel image format: {image_format}")
    if (arch == "arm32") != (image_format == "arm32-linux-image"):
        raise ValueError("arm32 requires the ARM-only arm32-linux-image format")
    if image_format != "arm32-linux-image":
        return
    if len(payload) < 52:
        raise ValueError("ARM image is truncated: header and entry instruction are required")
    magic = int.from_bytes(payload[0x24:0x28], "little")
    start = int.from_bytes(payload[0x28:0x2c], "little")
    end = int.from_bytes(payload[0x2c:0x30], "little")
    if magic != 0x016f2818:
        raise ValueError("invalid ARM Linux image magic")
    if start != 0x40010000:
        raise ValueError("ARM image must link at 0x40010000")
    if end <= start or end - start != len(payload):
        raise ValueError("ARM image file extent does not match the emitted bytes")
    instruction = int.from_bytes(payload[:4], "little")
    if instruction >> 24 != 0xea:
        raise ValueError("ARM image entry must be an unconditional ARM B instruction")
    immediate = instruction & 0x00ffffff
    if immediate & 0x00800000:
        immediate -= 0x01000000
    target = 8 + immediate * 4
    if target < 48 or target % 4 or target + 4 > len(payload):
        raise ValueError("ARM image entry branch must land after the header inside the emitted image")


def native_signal_profile(mode: str, defines: list[str], asflags: list[str], arch: str,
                          cxxflags: list[str] = ()) -> str:
    """Validate canonical runtime, diagnostics and early assembly configuration."""
    names = {"OK_NATIVE_SIGNAL_RUNTIME", "OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE", "OK_ENABLE_TEST_POINTS"}
    enabled = set()
    for name in names:
        values = [item for item in defines if item.split("=", 1)[0] == name]
        if values and values != [name]:
            raise ValueError(f"{name} requires one canonical bare definition")
        if values:
            enabled.add(name)
    def macros(flags):
        tokens = []
        for flag in flags:
            for token in shlex.split(flag):
                tokens.extend(token[4:].split(",") if token.startswith("-Wp,") else [token])
        result = []
        at = 0
        while at < len(tokens):
            token = tokens[at]
            if token in {"-D", "-U"}:
                if at + 1 >= len(tokens):
                    raise ValueError("incomplete SDK macro compiler option")
                at += 1
                operation, value = token, tokens[at]
            elif token.startswith(("-D", "-U")):
                operation, value = token[:2], token[2:]
            else:
                at += 1
                continue
            key = value.split("=", 1)[0]
            if key in names:
                if operation == "-U" or value != key:
                    raise ValueError("SDK runtime/diagnostic compiler macro override is forbidden")
                result.append(key)
            at += 1
        return result
    assembly = macros(asflags)
    compiler = macros(cxxflags)
    if compiler:
        raise ValueError("SDK runtime/diagnostic C++ definitions must use the canonical defines field")
    if len(assembly) != len(set(assembly)) or any(name not in enabled for name in assembly):
        raise ValueError("SDK assembly runtime/diagnostic definitions contradict canonical defines")
    runtime = "OK_NATIVE_SIGNAL_RUNTIME" in enabled
    private = "OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE" in enabled
    tests = "OK_ENABLE_TEST_POINTS" in enabled
    if private and (mode != "debug" or not tests or not runtime):
        raise ValueError("private signal diagnostics require Debug test points and native runtime")
    if mode == "release" and (tests or private or any(name != "OK_NATIVE_SIGNAL_RUNTIME" for name in assembly)):
        raise ValueError("Release SDK must not contain test points or private signal diagnostics")
    if arch == "mips64" and runtime != ("OK_NATIVE_SIGNAL_RUNTIME" in assembly):
        raise ValueError("MIPS64 runtime and early assembly admission must agree")
    return "bounded-bootcpu-v1" if runtime else "disabled"


def validate_module_abi(header: Path) -> None:
    """Check one actual typed native ABI declaration in the hashed SDK header."""
    source = shared_file_contract_code(header.read_text())
    pattern = r"^[ \t]*inline[ \t]+constexpr[ \t]+u32[ \t]+kernel_module_abi_version[ \t]*=[ \t]*([0-9]+)[ \t]*;[ \t]*$"
    if contract_declaration_values(source, "kernel_module_abi_version", pattern) != ["104"]:
        raise ValueError("SDK104 requires the compiled native module ABI104 header")


def validate_uapi_version(header: Path) -> None:
    """Check real unconditional version directives, excluding comment decoys."""
    source = header.read_text()
    if any(token in source for token in ('\\', '??', '%:')):
        raise ValueError("kernel SDK UAPI version rejects line splicing")
    source = re.sub(r"/\*.*?\*/|//[^\n]*", lambda match: re.sub(r"[^\n]", " ", match[0]),
                    source, flags=re.DOTALL)
    if any(token in source for token in ('/*', '*/', '"', "'")):
        raise ValueError("kernel SDK UAPI version has unsupported syntax")
    directives = [" ".join(line.split()) for line in source.split("\n") if line.lstrip().startswith("#")]
    for component, expected in (("MAJOR", "0"), ("MINOR", "23"), ("PATCH", "0")):
        name = "OK_UAPI_VERSION_" + component
        definitions = [line for line in directives if re.match(r"#define " + name + r"(?:\s|\(|$)", line)]
        if definitions != ["#define " + name + " " + expected]:
            raise ValueError(f"kernel SDK UAPI version requires UAPI 0.23.0: invalid {component.lower()} version")


NATIVE_MODULE_PROFILE = "okmod-elf-rel-v1"
# Module-to-module imports (manifest "module_import_profile"): a module lists the
# modules it requires as NUL-terminated names in the non-loaded section
# .ok_module_requires (OK_MODULE_REQUIRES); its exports' linkage names are the
# NUL-terminated strings of .rodata.ok_module_export_names (OK_MODULE_EXPORT).
# An undefined symbol must be in module/exports.txt or exported by a module the
# importer requires; importing from a module it does not require is refused,
# as the kernel loader refuses it.
NATIVE_MODULE_IMPORT_PROFILE = "okmod-requires-v1"
MODULE_REQUIRES_SECTION = ".ok_module_requires"
MODULE_EXPORT_NAMES_SECTION = ".rodata.ok_module_export_names"
MODULE_NAME_CAPACITY = 48


def module_object_sections(data: bytes) -> dict[str, tuple[int, int, bytes]]:
    """{name: (type, flags, contents)} of one ELF relocatable module object (either class and byte order)."""
    if data[:4] != b"\x7fELF" or data[4] not in (1, 2) or data[5] not in (1, 2):
        raise ValueError("module object is not ELF")
    wide, order = data[4] == 2, "<" if data[5] == 1 else ">"
    if struct.unpack_from(order + "H", data, 16)[0] != 1:
        raise ValueError("module object is not an ELF relocatable object")
    shoff = struct.unpack_from(order + ("Q" if wide else "I"), data, 40 if wide else 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from(order + "HHH", data, 58 if wide else 46)
    if shnum == 0 or shstrndx >= shnum or shoff + shnum * shentsize > len(data):
        raise ValueError("module object section table is invalid")
    headers = []
    for index in range(shnum):
        at = shoff + index * shentsize
        if wide:
            name, kind, flags, _, offset, size = struct.unpack_from(order + "IIQQQQ", data, at)
        else:
            name, kind, flags, _, offset, size = struct.unpack_from(order + "IIIIII", data, at)
        if kind != 8 and offset + size > len(data):
            raise ValueError("module object section exceeds the file")
        headers.append((name, kind, flags, offset, size))
    names = headers[shstrndx]
    sections: dict[str, tuple[int, int, bytes]] = {}
    for name, kind, flags, offset, size in headers[1:]:
        start = names[3] + name
        text = data[start:data.index(b"\0", start)].decode()
        # COMDAT groups repeat names; the contract's sections are unique.
        if text in sections and text in (MODULE_REQUIRES_SECTION, MODULE_EXPORT_NAMES_SECTION):
            raise ValueError(f"module object has two {text} sections")
        sections.setdefault(text, (kind, flags, b"" if kind == 8 else data[offset:offset + size]))
    return sections


def nul_separated(contents: bytes, what: str) -> list[str]:
    if not contents:
        return []
    if not contents.endswith(b"\0"):
        raise ValueError(f"module {what} list is unterminated")
    names = contents[:-1].split(b"\0")
    if any(not name for name in names):
        raise ValueError(f"module {what} list has an empty name")
    return [name.decode() for name in names]


def module_requirements(data: bytes) -> list[str]:
    """The module names a module object requires (.ok_module_requires), checked as the kernel loader checks them."""
    found = module_object_sections(data).get(MODULE_REQUIRES_SECTION)
    if found is None:
        return []
    kind, flags, contents = found
    if kind != 1 or flags & 0x2 or not contents:
        raise ValueError("module requirement section must be non-empty PROGBITS without SHF_ALLOC")
    names = nul_separated(contents, "requirement")
    if any(len(name) >= MODULE_NAME_CAPACITY for name in names) or len(names) != len(set(names)):
        raise ValueError("module requirement names are too long or repeated")
    if len(names) > 8:
        raise ValueError("module requires more modules than the loader bound (8)")
    return names


def module_export_names(data: bytes) -> list[str]:
    """The linkage names a module object exports to later modules (OK_MODULE_EXPORT)."""
    found = module_object_sections(data).get(MODULE_EXPORT_NAMES_SECTION)
    names = nul_separated(found[2], "export") if found else []
    if len(names) != len(set(names)):
        raise ValueError("module exports a name twice")
    return names


def check_module_imports(name: str, imports: set[str], kernel_exports: set[str], requirements: list[str],
                         modules: dict[str, set[str]]) -> None:
    """Refuse a module whose imports the kernel and the modules it requires do not satisfy.

    `modules` maps each module name the packager knows to its export names; every
    requirement must be among them. An import only another, unrequired module
    exports is refused like an unresolved one, naming that module.
    """
    if name in requirements:
        raise ValueError(f"module {name} requires itself")
    missing_modules = sorted(set(requirements) - modules.keys())
    if missing_modules:
        raise ValueError(f"module {name} requires modules that are not supplied: {', '.join(missing_modules)}")
    provided = set(kernel_exports)
    for required in requirements:
        provided |= modules[required]
    unresolved = sorted(imports - provided)
    undeclared = {symbol: other for other, exports in modules.items() if other not in requirements and other != name
                  for symbol in unresolved if symbol in exports}
    if undeclared:
        raise ValueError(f"module {name} imports from modules it does not require: " +
                         ", ".join(f"{symbol} ({other})" for symbol, other in sorted(undeclared.items())))
    if unresolved:
        raise ValueError(f"module {name} imports symbols neither the kernel nor its required modules export: "
                         + ", ".join(unresolved))


def kernel_module_exports(kernel_elf: Path) -> list[str]:
    """The linkage names in the linked image's export table (src/core/module_exports.cpp).

    Reads the records between ok_kernel_module_exports_begin and _end from the
    exact ELF the SDK ships, so the list is what the loader resolves against.
    """
    data = kernel_elf.read_bytes()
    if data[:4] != b"\x7fELF":
        raise ValueError("kernel ELF is not ELF")
    wide, order = data[4] == 2, "<" if data[5] == 1 else ">"
    word = "Q" if wide else "I"
    shoff = struct.unpack_from(order + word, data, 40 if wide else 32)[0]
    shentsize, shnum = struct.unpack_from(order + "HH", data, 58 if wide else 46)
    sections = []
    for index in range(shnum):
        at = shoff + index * shentsize
        if wide:
            _, kind, _, addr, offset, size, link, _, _, entsize = struct.unpack_from(order + "IIQQQQIIQQ", data, at)
        else:
            _, kind, _, addr, offset, size, link, _, _, entsize = struct.unpack_from(order + "IIIIIIIIII", data, at)
        sections.append((kind, addr, offset, size, link, entsize))
    symbols = {}
    for kind, _, offset, size, link, entsize in sections:
        if kind != 2 or not entsize:
            continue
        strings = sections[link][2]
        for at in range(offset, offset + size, entsize):
            if wide:
                name, _, _, _, value, _ = struct.unpack_from(order + "IBBHQQ", data, at)
            else:
                name, value, _, _, _, _ = struct.unpack_from(order + "IIIBBH", data, at)
            end = data.index(b"\0", strings + name)
            symbols[data[strings + name:end].decode()] = value

    def file_offset(address: int) -> int:
        for kind, addr, offset, size, _, _ in sections:
            if kind != 8 and addr and addr <= address < addr + size:
                return offset + address - addr
        raise ValueError(f"kernel export table address {address:#x} is not in a file-backed section")

    if "ok_kernel_module_exports_begin" not in symbols or "ok_kernel_module_exports_end" not in symbols:
        raise ValueError("kernel ELF has no module export table")
    begin, end = symbols["ok_kernel_module_exports_begin"], symbols["ok_kernel_module_exports_end"]
    record = 16 if wide else 8
    if end <= begin or (end - begin) % record:
        raise ValueError("kernel module export table bounds are invalid")
    names = []
    for address in range(begin, end, record):
        target, name = struct.unpack_from(order + word * 2, data, file_offset(address))
        at = file_offset(name)
        text = data[at:data.index(b"\0", at)].decode()
        if not target or not text:
            raise ValueError("kernel module export record is empty")
        names.append(text)
    if len(names) != len(set(names)):
        raise ValueError("kernel module export table names a symbol twice")
    return names


def validate_bios_extent(boot: bytes, image_size: int) -> int:
    """Match the fixed disk image to the code-visible BIOS transfer extent."""
    capacity = 1024 * 32 * 512
    if image_size != 512 + capacity:
        raise ValueError("BIOS image does not match the exported 16 MiB loader extent")
    if (len(boot) != 512 or boot[0x1f0:0x1f4] != b"OKB2" or
            int.from_bytes(boot[0x1f4:0x1f8], "little") != capacity or
            boot[-2:] != b"\x55\xaa"):
        raise ValueError("BIOS boot sector does not declare the exported 16 MiB loader extent")
    return capacity


def export(args: argparse.Namespace) -> None:
    profile = native_signal_profile(args.mode, args.define, args.asflag, args.arch, args.cxxflag)
    reboot_backend = terminal_reboot_backend(args.arch, args.define, args.cxxflag, args.asflag)
    poweroff_backend = terminal_poweroff_backend(args.arch, args.define, args.cxxflag, args.asflag)
    validate_module_abi(args.headers / "ok/core/module.hpp")
    scheduler_contract = (args.headers / "ok/sched/scheduler.hpp").read_text()
    for declaration in ("user_init_pid = 1", "create_init_process(", "user_adoption_target("):
        if declaration not in scheduler_contract:
            raise ValueError("SDK104 lacks designated init/adoption scheduler contract: " + declaration)
    validate_uapi_version(args.headers / "ok/uapi/syscall.h")
    validate_common_profile(args.headers)
    validate_udp_profile(args.headers)
    validate_tcp_profile(args.headers)
    validate_shared_file_profile(args.headers)
    validate_unix_pathname_profile(args.headers)
    validate_directory_create_profile(args.headers)
    validate_futex_wake_operation_profile(args.headers)
    validate_futex_requeue_profile(args.headers)
    validate_native_credentials_profile(args.headers)
    validate_native_console_input_profile(args.headers)
    validate_native_persistent_sync_profile(args.headers)
    validate_native_mount_info_profile(args.headers)
    validate_native_power_profile(args.headers)
    validate_native_metadata_profile(args.headers)
    validate_native_sessions_profile(args.headers)
    validate_native_group_signal_profile(args.headers)
    validate_native_console_control_profile(args.headers)
    validate_native_pty_profile(args.headers)
    validate_native_tty_profile(args.headers)
    validate_native_job_control_profile(args.headers)
    validate_native_process_jobs_profile(args.headers)
    validate_boot_archive_directory_profile(args.headers)
    validate_native_termination_profile(args.headers)
    validate_native_audio_profile(args.headers)
    _, directives = uapi_contract_directives(args.headers / "ok/uapi/syscall.h", "OK_UAPI_SYSCALL_H",
                                             ["#ifndef OK_UAPI_SYSCALL_H", "#endif"], "child events")
    require_uapi_defines(directives, {"OK_SYS_CHILD_EVENTS": "1036ULL", "OK_NATIVE_CHILD_EVENTS_VERSION": "1U"},
                         "child events")
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".kernel-sdk-", dir=output.parent) as tmp:
        stage = Path(tmp)
        for name in ("lib", "boot", "image", "module"):
            (stage / name).mkdir()
        shutil.copytree(args.headers, stage / "include")
        shutil.copy2(args.library, stage / "lib/libokernel.a")
        boot_archive_receipt = construct_boot_archive(args, stage)
        shutil.copy2(args.linker_script, stage / "boot/linker.ld")
        shutil.copy2(args.kernel_bin, stage / "image/kernel.bin")
        shutil.copy2(args.kernel_elf, stage / "image/kernel.elf")
        validate_image(args.arch, args.image_format, (stage / "image/kernel.bin").read_bytes())
        exports = kernel_module_exports(stage / "image/kernel.elf")
        (stage / "module/exports.txt").write_text("".join(name + "\n" for name in exports))
        if args.image_format == "bios-disk":
            if args.boot_sector is None:
                raise ValueError("bios-disk SDK requires --boot-sector")
            shutil.copy2(args.boot_sector, stage / "boot/boot16.bin")
        compiler_target = subprocess.check_output([str(args.compiler), "-dumpmachine"], text=True).strip()
        if compiler_target != args.triple:
            raise ValueError(f"compiler target {compiler_target} != {args.triple}")
        compiler_version = subprocess.check_output([str(args.compiler), "-dumpfullversion"], text=True).strip()
        manifest = {
            "schema": 1, "kernel_version": args.version, "abi_version": 104,
            "arch": args.arch, "mode": args.mode, "triple": args.triple,
            "native_signal_profile": profile,
            "native_audio_profile": NATIVE_AUDIO_PROFILE,
            "native_init_profile": "designated-pid1-native-linux-adoption-v2",
            "native_termination_profile": NATIVE_TERMINATION_PROFILE,
            "native_credentials_profile": NATIVE_CREDENTIALS_PROFILE,
            "native_console_input_profile": NATIVE_CONSOLE_INPUT_PROFILE,
            "native_persistent_sync_profile": NATIVE_PERSISTENT_SYNC_PROFILE,
            "native_mount_info_profile": NATIVE_MOUNT_INFO_PROFILE,
            "native_power_profile": NATIVE_POWER_PROFILE,
            "native_metadata_profile": NATIVE_METADATA_PROFILE,
            "native_sessions_profile": NATIVE_SESSIONS_PROFILE,
            "native_group_signal_profile": NATIVE_GROUP_SIGNAL_PROFILE,
            "native_console_control_profile": NATIVE_CONSOLE_CONTROL_PROFILE,
            "native_pty_profile": NATIVE_PTY_PROFILE,
            "native_tty_profile": NATIVE_TTY_PROFILE,
            "native_job_control_profile": NATIVE_JOB_CONTROL_PROFILE,
            "native_process_jobs_profile": NATIVE_PROCESS_JOBS_PROFILE,
            "terminal_reboot_backend": reboot_backend,
            "terminal_poweroff_backend": poweroff_backend,
            "boot_archive_directory_profile": BOOT_ARCHIVE_DIRECTORY_PROFILE,
            "ext4_ordered_data_profile": "bounded-mounted-dirty-existing-file-v1",
            "ext4_directory_rename_profile": "bounded-mounted-dirty-same-dir-absent-fit-or-relocate-ordered-home-v2",
            "ext4_empty_create_profile": "bounded-mounted-dirty-empty-regular-initial-attrs-ordered-home-v1",
            "ext4_first_data_profile": "bounded-mounted-dirty-fresh-empty-first-block-ordered-home-v1",
            "ext4_next_data_profile": "bounded-mounted-dirty-aligned-inline-next-block-ordered-home-v1",
            "ext4_common_opening_profile": COMMON_PROFILE,
            "ext4_directory_create_profile": DIRECTORY_CREATE_PROFILE,
            "native_udp_profile": NATIVE_UDP_PROFILE,
            "linux_udp_profile": LINUX_UDP_PROFILE,
            "native_udp_connected_profile": CONNECTED_UDP_PROFILE,
            "native_tcp_profile": NATIVE_TCP_PROFILE,
            "linux_tcp_profile": LINUX_TCP_PROFILE,
            "native_tcp_accept_profile": NATIVE_TCP_ACCEPT_PROFILE,
            "linux_tcp_accept_profile": LINUX_TCP_ACCEPT_PROFILE,
            "native_unix_pathname_profile": UNIX_PATHNAME_PROFILE,
            "linux_unix_pathname_profile": UNIX_PATHNAME_PROFILE,
            "native_shared_file_profile": NATIVE_SHARED_FILE_PROFILE,
            "linux_shared_file_profile": LINUX_SHARED_FILE_PROFILE,
            "native_futex_wake_operation_profile": FUTEX_WAKE_OPERATION_PROFILE,
            "linux_futex_wake_operation_profile": FUTEX_WAKE_OPERATION_PROFILE,
            "native_futex_requeue_profile": FUTEX_REQUEUE_PROFILE,
            "linux_futex_requeue_profile": FUTEX_REQUEUE_PROFILE,
            "image_format": args.image_format, "kernel_gui": "OK_ENABLE_KERNEL_GUI" in args.define, "compiler": {"family": "gcc", "version": compiler_version},
            "cxxflags": args.cxxflag, "asflags": args.asflag, "ldflags": args.ldflag, "defines": args.define,
            # Native modules: compile with cxxflags + module_cxxflags, merge with
            # `<triple>-ld -r` + module_ldflags; imports must be in module_exports or
            # exported by a module the importer requires (module_import_profile).
            "module_profile": NATIVE_MODULE_PROFILE, "module_cxxflags": getattr(args, "module_cxxflag", []),
            "module_ldflags": getattr(args, "module_ldflag", []), "module_exports": "module/exports.txt",
            "module_import_profile": NATIVE_MODULE_IMPORT_PROFILE,
            "files": {},
        }
        if args.image_format == "bios-disk":
            manifest["bios_payload_bytes"] = validate_bios_extent(
                (stage / "boot/boot16.bin").read_bytes(), (stage / "image/kernel.bin").stat().st_size)
        for artifact in sorted(stage.rglob("*")):
            if artifact.is_file():
                manifest["files"][artifact.relative_to(stage).as_posix()] = hashlib.sha256(artifact.read_bytes()).hexdigest()
        (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        # Publish only a complete directory. A failed export leaves the previous
        # SDK untouched; readers can never observe partially copied artifacts.
        backup = output.with_name(output.name + ".previous")
        if backup.exists():
            shutil.rmtree(backup)
        if output.exists():
            output.rename(backup)
        published = False
        try:
            stage.rename(output)
            published = True
            boot_archive_receipt = finish_boot_archive_receipt(boot_archive_receipt, output)
        except (OSError, ValueError):
            if published:
                # Preserve the failed new export in the existing temporary
                # directory so its cleanup cannot remove the previous SDK.
                output.rename(stage)
            if backup.exists():
                backup.rename(output)
            raise
        if backup.exists():
            shutil.rmtree(backup)
    print(BOOT_ARCHIVE_RECEIPT_PREFIX + json.dumps(boot_archive_receipt, sort_keys=True,
                                                 separators=(",", ":")), flush=True)
    print(f"[kernel-sdk] exported {args.arch}/{args.mode}: {output}")


def main() -> None:
    if len(sys.argv) > 1 and sys.argv[1] == "validate-image":
        parser = argparse.ArgumentParser(description="Validate a kernel boot image before publication")
        parser.add_argument("--arch", required=True)
        parser.add_argument("--image-format", required=True)
        parser.add_argument("--kernel-bin", type=Path, required=True)
        args = parser.parse_args(sys.argv[2:])
        try:
            validate_image(args.arch, args.image_format, args.kernel_bin.read_bytes())
        except (ValueError, OSError) as exc:
            parser.exit(1, f"kernel image error: {exc}\n")
        return
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("output", "headers", "library", "linker-script", "kernel-bin", "kernel-elf", "compiler", "ar"):
        parser.add_argument("--" + name, type=Path, required=True)
    for name in ("arch", "mode", "triple", "image-format"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--version", default="0.1.0")
    parser.add_argument("--boot-sector", type=Path)
    parser.add_argument("--boot-object", type=Path, action="append", required=True)
    for name in ("cxxflag", "asflag", "ldflag", "define", "module-cxxflag", "module-ldflag"):
        parser.add_argument("--" + name, action="append", default=[])
    export(parser.parse_args())


if __name__ == "__main__":
    main()
