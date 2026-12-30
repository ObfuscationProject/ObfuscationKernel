# Lock order in short

The ranks are in `include/ok/smp/lock.hpp`. [Locking](locking.md) has one row
per lock and the reasons. This page is the short form: who takes what inside
what, and where interrupts matter.

## Three rules

1. A CPU takes locks in rising rank. Two locks of one rank never nest.
2. Below rank 30 a lock is a gate. Its holder may wait: for a disk, a page, a
   user copy or another CPU. A waiter for a gate serves its interrupts.
3. From rank 30 a lock is a spin lock. Its holder does not wait, does not
   copy user memory, does not take a gate and does not call `quiesce_root`.

A wait that another CPU must end first gives back the kernel lock and the
signal gate, and takes them again in rank order.

## Table of ranks

| Rank | Locks | Kind |
| --- | --- | --- |
| 10 | `big_kernel` | gate |
| 12 | `signal` | gate, shared or exclusive |
| 13 | `timer_owner`, `net_service` | gate |
| 14 | `socket`, `vfs_namespace` | gate |
| 15 | `net_publish`, `ram_names`, `storage_poll` | gate |
| 16 to 19 | `ofd_position`, `file_write`, `mapped_file`, `fs_provider` | gate |
| 20 to 24 | `block_request`, `shm`, `mm`, `console_writer`, `audio` | gate |
| 30 to 39 | `files`, `ofd_table`, `pipe`, `tty`, `net_stack`, `ram_topology` | spin |
| 40 | `page_cache`, `sysv` | spin |
| 41 | `mqueue`, `inotify`, `window` | spin |
| 42 to 47 | `futex_bucket`, `futex_bucket_second`, `module_maps`, `module_files`, `task_table`, `file_requests` | spin |
| 48 | `device`: the lowest rank a bottom half takes | spin |
| 49 to 57 | `module_rcu`, `wait_hash`, `module_workqueue`, `task`, `timer_index`, `module_wait`, `deadline`, `timer_queue`, `module_tasks`, `run_queue`, `module_timers` | spin |
| 58 to 75 | `ipi`, `entry_stack`, `mm_retire`, `tlb`, `arch_spaces`, `shared_files`, `object_pool`, `kernel_mappings`, `page_pool`, `module_pages`, `slab`, `reclaim`, `frame`, `promise` | spin |
| 80 | `irq_router`: the lowest rank a top half takes | spin |
| 82 to 96 | `realtime_clock`, `monotonic_clock`, `affinity_report`, `hotplug_request`, `console`, `runtime_status`, `driver_abi`, `pci_message`, `pci_config` | spin |

## Who takes what inside what

An arrow means "inside the hold of the left lock". A comma means one after
the other, with the first one released.

| Path | Order |
| --- | --- |
| System V call | `signal` → `sysv` → `task` → `deadline`, `run_queue` |
| System V page at first touch | `mm` → `sysv` → `shared_files` → `page_pool` → `frame` |
| Message queue call | `signal` → `mqueue` → `page_pool`, then `wait_hash` → `task` without `mqueue` |
| Queue notification set | `signal` → `files` → `mqueue` → `page_pool` |
| Route socket call | `net_service` → `ofd_table`, `net_stack`, `wait_hash` → `task` |
| Carrier change | `net_service` → route queue → `wait_hash` → `task` |
| Signal sent | `signal` → `task_table` → `task`, then `run_queue`, then the IPI |
| First touch of a page | `mm` → `page_cache`, `page_pool` → `frame`, then the table entry |
| Page taken back | `mm` → `quiesce_root`, `futex_bucket`, `page_cache` → `page_pool` |
| Futex wait | `futex_bucket` → one user word, `task` → `deadline` |
| Thread placed on a CPU | `task` → `run_queue` |
| Timer of a process | `signal` shared → `timer_owner` → `timer_index`, `timer_queue` |

The signal gate is one lock for all processes. System V calls, message
queues and signals of all CPUs therefore take turns.

## Sleeping without losing a wake

Every sleeper keeps one order: register the ticket, link it where the waker
looks, check the condition again, then sleep. Every waker changes the
condition first and looks for sleepers second. Two kinds of path need more:

- System V and message queues hand the result over. The waker finishes the
  transfer for the sleeper. A signal that arrives later finds a completed
  ticket and must not start the call again.
- A receive on a route socket holds `net_service` from its empty check to
  the armed deadline (`batch_messages`). A link change takes the same gate, so
  it comes before the check or after the sleeper is linked.

Exec, exit and a killed thread cancel each kind of wait through
`cancel_descriptor_waits`. The cancel takes the ticket out of its queue and
gives the turn to the next sleeper.

## New pages and other CPUs

A sibling thread can reach a page the moment its table entry is stored. The
fill of the page must be visible before that. `publish_leaf`
(`ok/arch/execution_spaces.hpp`) is a release store for this reason, and each
backend that runs several CPUs uses it for each new entry. A barrier after
the store is too late. The same rule holds for a new table: it is cleared,
then linked with release.

In the other direction a frame is freed only after its entry is gone, the
translation caches are told, and `quiesce_root` has seen every CPU leave the
address space.

## Interrupts

Kernel code runs with interrupts masked on most paths. A CPU serves its
interrupts when it returns to user mode, waits for a gate, polls
a device or halts.

| Where | May take | Must not |
| --- | --- | --- |
| Top half: a device line, the tick, an IPI | 80 and up | wait, wake a thread directly, touch user memory |
| Bottom half: network, disk, input, sound, serial line | 48 and up | take a gate, a descriptor or a queue lock |
| CPU 0 between steps: link poll, timers, owed signals, memory reclaim | everything, from no lock | keep a gate while it halts |
| Any CPU while it waits for a gate | 48 and up, through the bottom halves it serves | take a lock below 48 |

- A bottom half can run on any CPU, inside any gate wait. That is why every
  lock below 48 is safe from it and why a driver's lock is 48 or higher.
- The network bottom half only posts. The link poller on CPU 0 takes
  `net_service` later and does the work, including carrier changes.
- The router lock, the PCI locks and the halt check mask interrupts
  themselves. A waiter for an event tests its sequence with interrupts
  masked, so an interrupt that comes later ends the halt.
- An idle CPU other than CPU 0 has no timer. Each kind of work for it must
  send an IPI. `ReturnWork` and the run queue do so.
