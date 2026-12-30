"""Place hosted models that can reuse support objects together, longest groups first."""
from collections import Counter
from dataclasses import dataclass
import json
from pathlib import Path

# Each of these runners' default invocations is the union of its ten --arch
# invocations. Keep equal configurations on one worker for a given profile.
PROFILE_GROUPS = (
    ('native_futex', 'native_pipe_read_continuation', 'native_pipe_vector_continuation',
     'native_pipe_vector_origin', 'native_poll_objects', 'native_robust', 'native_signal_runtime',
     'native_sleep_interruption', 'native_syscall_origin', 'native_threads'),
    ('native_futex_operations', 'native_futex_bucket'),
    ('native_exec_eviction',), ('native_exec_arguments',),
    ('child_autoreap_scheduler', 'native_child_exit_lifecycle'),
    ('deadline_heap', 'descriptor_races', 'group_transition', 'wait_hash', 'wait_park_race'),
    ('native_entry_stacks', 'process_sessions', 'thread_lifecycle'),
    ('file_attributes', 'initial_child', 'path_reference', 'process_resources', 'fd_readiness'),
    ('vfs_mount_preflight', 'vfs_mount_snapshot'),
)
SHARED = (
    ('linux_fds', 'linux_directory', 'linux_openat', 'linux_paths', 'linux_pipes', 'linux_poll'),
    ('linux_positional', 'linux_process', 'linux_seek', 'linux_select', 'linux_umask', 'native_stat'),
    ('linux_clock_set', 'linux_mkdir', 'linux_rename', 'linux_sleep', 'native_thread_io', 'native_wait_ownership'),
    ('linux_desktop', 'native_poll'),
    ('access_semantics', 'console_input', 'linux_clone_preparation', 'linux_credentials', 'native_credentials'),
    ('native_child_exit_exec_audit', 'native_child_wait_signal', 'native_console_control', 'native_futex_signal'),
    ('native_group_signal', 'native_mount_info', 'native_pipe_vector_signal', 'native_pipe_write_signal'),
    ('native_poll_signal', 'native_poll_temporary_mask', 'native_process_signal', 'native_sessions'),
    ('native_signal_exec', 'native_signal_target', 'native_signal_wait', 'native_tty', 'terminal_control'),
)


def timings(path=Path(__file__).with_name('hosted_times.json')):
    data = json.loads(path.read_text())
    times = data['measured']
    for seconds, names in data['estimated'].items():
        for name in names:
            if name in times:
                raise ValueError('duplicate hosted timing for ' + name)
            times[name] = int(seconds)
    if any(type(t) is not int or t <= 0 for t in times.values()):
        raise ValueError('hosted timings must be positive seconds')
    return times


@dataclass(frozen=True)
class Job:
    name: str
    arch: str | None
    seconds: int
    weight: int

    def limit(self, sanitize):
        # Lock waits and a fully cold cache count against the runner's clock.
        return max(1800, self.seconds * (8 if sanitize else 3))


def check_coverage(shards, names, profiles):
    split = {name for group in PROFILE_GROUPS for name in group} if len(shards) >= len(profiles) else set()
    expected = Counter((name, arch) for name in names for arch in (profiles if name in split else (None,)))
    actual = Counter((job.name, job.arch) for shard in shards for job in shard)
    if expected != actual:
        raise ValueError(f'hosted shard coverage: missing {expected - actual}, extra {actual - expected}')
    for shard in shards:
        if len({job.name for job in shard}) != len(shard):
            raise ValueError('duplicate runner output directory within shard')


def schedule(names, profiles, count, times):
    if count < 1:
        raise ValueError('positive shard count required')
    groups = []
    assigned = set()

    def add(group, arches):
        group = [name for name in group if name in names]
        if not group:
            return
        assigned.update(group)
        for arch in arches:
            jobs = []
            for name in group:
                seconds = max(1, (times.get(name, 1200) + len(arches) - 1) // len(arches))
                # Charge shared support once. Later builds still preprocess,
                # compile their own fixture, link and execute.
                weight = max(1, seconds // 3) if jobs else seconds
                jobs.append(Job(name, arch, seconds, weight))
            groups.append(jobs)

    if count >= len(profiles):
        for group in PROFILE_GROUPS:
            add(group, profiles)
    for group in SHARED:
        add(group, (None,))
    for name in sorted(set(names) - assigned):
        add((name,), (None,))

    shards = [[] for _ in range(count)]
    loads = [0] * count
    placed = [set() for _ in shards]
    for group in sorted(groups, key=lambda jobs: -sum(job.weight for job in jobs)):
        candidates = (i for i in range(count) if group[0].name not in placed[i])
        index = min(candidates, key=loads.__getitem__)
        shards[index].extend(group)
        placed[index].update(job.name for job in group)
        loads[index] += sum(job.weight for job in group)
    check_coverage(shards, names, profiles)
    return [sorted(shard, key=lambda job: (-job.weight, job.name)) for shard in shards]
