# Event queue

A program that serves many connections waits for *something* to happen, then
does the work. With `epoll` those are separate system calls: wait, learn that
a stream is readable, read it, write the answer, wait again. `/dev/events`
does them in one call. The program hands over a batch of operations ("receive
into this buffer", "accept a connection"), sleeps, and gets back results
("read 320 bytes", "accepted on descriptor 8").

The C interface is [`ok/uapi/event_queue.h`](../../include/ok/uapi/event_queue.h).
It is the same for native and Linux programs. `epoll`, `poll` and the
ordinary calls stay as they are.

| File | Responsibility |
| --- | --- |
| `ok/uapi/event_queue.h` | Records, numbers and limits |
| `ok/event/queue.hpp` | The operations of one queue: admission, order, cancellation, expiry. No lock, copy or wait |
| `src/user/runtime/event_queue.cpp` | The node, the attempts, user copies, sleeping and waking |
| `ok/event/node.hpp` | The hooks other kernel units call |

## Use

Open `/dev/events` read-write (character device 10, 245, mode 0666), call
`EQ_SETUP` once with the number of operations the queue may hold, then
`EQ_ENTER` in a loop. Each request is an `ioctl` whose number is `EQ_COMMAND`
plus an ordinal and whose argument is one record, aligned to 8 bytes.

```c
struct eq_batch b = {sizeof b, EQ_VERSION, 0, n, 64,
                     n ? (uintptr_t)ops : 0, (uintptr_t)results, UINT64_MAX};
int r = ioctl(queue, EQ_COMMAND + EQ_ENTER, &b);
for (int i = 0; i < (r & EQ_COUNT); ++i)
    handle(&results[i]);
```

| Request | Effect |
| --- | --- |
| `EQ_SETUP` | Exactly `depth` places, 1 to 1024, or a failure. Once per open |
| `EQ_QUERY` | Supported operations and limits. Allowed before setup |
| `EQ_ENTER` | Submits up to 64 operations, takes up to 64 answers, may sleep |
| `EQ_CANCEL` | Ends one operation by its id |
| `EQ_KICK` | Wakes the sleeping reader, or lets the next one return at once |
| `EQ_SHUTDOWN` | Refuses further submissions and cancels what is left |
| `EQ_DISABLE` | This process and its children can never set up a queue again |

`EQ_MAKE_SENDER` and the later ordinals are reserved and answer `EOPNOTSUPP`.

### Operations

| Operation | Target | Answer |
| --- | --- | --- |
| `EQ_RECV` | TCP stream | Bytes received, at most `len`. 0 is the end of the stream |
| `EQ_SEND` | TCP stream | Bytes the stream took, possibly fewer than `len`. No `SIGPIPE`: `-EPIPE` |
| `EQ_ACCEPT` | Listening TCP socket | A new descriptor, nonblocking and close-on-exec |
| `EQ_WATCH` | See below | The ready mask, once |

A transfer on another kind of socket answers `-EOPNOTSUPP` and leaves it alone:
watch it and use the ordinary call. One on anything else answers `-ENOTSOCK`.

`EQ_WATCH` takes TCP, UDP, Unix and route sockets, pipes, PTYs, eventfds,
timerfds, message queues and inotify instances. Unix streams use the caller's
`poll` rules. Native callers see an error when the peer stops reading.
The following watches also use the same levels as `poll` for the queue
owner. A watch consumes no data.

| Descriptor | Readiness |
| --- | --- |
| `/dev/windows` | Events for this connection. An ended connection can report both input and hangup. |
| `/dev/displayN` | Display events, including a pending revocation. |
| `/dev/input/eventN` | Queued input under the seat lease. Loss of the lease reports an error. |
| `/dev/audio0` | The audio provider's status, output space, error and hangup bits. Only unit 0 is registered. |
| Native child events (`OK_SYS_CHILD_EVENTS`) | A child exit the caller could collect. Reaping is still the caller's job. |

Only requested input, output and read hangup bits are returned. `EQ_HUP` and
`EQ_ERR` need no request. Closing the submitted fd ends a pending watch with
`-EBADF` even if a duplicate keeps the open description alive.

The seat control node has no data readiness. Other devices and consoles
lack a queue wake contract, and regular files, epoll instances and queues
are outside the watch set. These targets answer `-EOPNOTSUPP`.

The other opcodes in the header are reserved. A batch that uses one, or one of
the flags other than `EQ_NOSIGNAL`, is refused with `EOPNOTSUPP`.

### Rules

- **A batch is accepted whole or not at all.** A negative result of `EQ_ENTER`
  means that nothing was submitted and no answer taken. Any other result means
  that all of the batch was accepted: never submit it again. `EQ_COUNT` masks
  the number of answers.
- **Every accepted operation gives one answer.** A closed target or a bad
  buffer is that operation's own answer, not the batch's.
- **Ids** are nonzero and increase within a queue. Threads that share a queue
  must allocate and submit ids in one order. `user_data` comes back unchanged.
- **Buffers** belong to the operation until its answer arrives, after a
  cancellation as well. The kernel copies through the mapping of the moment,
  as a blocked `recv` does. It pins no pages.
- **A place** stays taken until the answer is taken. A full queue answers
  `EAGAIN`: take answers first.
- **Order.** Receives on one stream are attempted and answered in submission
  order, and so are its sends and the accepts of one listener. A short send
  is an answer: submit the rest before anything else for that stream.
- **`O_NONBLOCK`** on the target does not matter. An operation that cannot
  proceed waits. It never changes the target's flags.
- **Errors** in `eq_result` are negative `OK_E*` numbers of
  `ok/uapi/syscall.h` on every profile and for both personalities. The result
  of the `ioctl` itself follows the caller's own numbers.

### Waiting

`until` is an absolute `CLOCK_MONOTONIC` time in nanoseconds: 0 does not sleep
and `UINT64_MAX` has no limit. One answer is enough to return. One thread at a
time takes answers. A second one gets `EBUSY`, before anything of its batch is
accepted. Other threads may submit with `cap` 0, cancel and kick meanwhile; the
sleeping reader learns of everything they cause.

| Bit | Meaning |
| --- | --- |
| `EQ_KICKED` | A kick came. Several kicks before a return count once |
| `EQ_AGAIN` | The call did its share of work and more is due. Enter again |
| `EQ_INTR` | A signal ended the sleep, and the batch had been accepted |
| `EQ_FAULT` | The batch was accepted, but the answers could not be written. They stay |
| `EQ_END` | The queue was shut down and its last answer taken |

A call that submitted nothing reports a signal as `EINTR`, unwritable memory as
`EFAULT` and the loss of its descriptor during the sleep as `EBADF`. With a
batch the last one is `EQ_AGAIN`. `EQ_ENTER` is never restarted, with `SA_RESTART` either.

### Cancelling and closing

`EQ_CANCEL` returns 0 and the operation answers `-ECANCELED`, `EINPROGRESS` if
an attempt runs right now, whose outcome then stands, `EALREADY` once the
answer is decided and `ENOENT` when it was taken. Bytes that moved are always
the answer. A cancelled receive leaves its bytes in the stream.

A `deadline` in the operation ends it with `-ETIMEDOUT`.

Operations keep no reference on their target. Closing the descriptor ends them
with `-EBADF` and sends the FIN at once, even if a duplicate or another
process holds the stream. A new file under the same number is not theirs.

The queue belongs to the process that opened it. It closes on `exec`, a fork
does not inherit it and `SCM_RIGHTS` refuses it. The last close abandons what
is left without an answer.

## How it works

An attempt is the nonblocking step the system call makes, on a thread of the
owning process, with the provider's own locks. If there is nothing to do, the
operation joins the queue's *interest set*: an epoll instance without a
descriptor. TCP, pipes and the rest announce a change to it exactly as they do
to `epoll`, so no provider knows about event queues. An announcement only makes
the operation due. The next attempt decides.

A reader collects initial announcements before arming a wait. The second
look after registration covers changes since the first attempt. Windows
use the file's indexed channel. For a provider on epoll's scan list the
reader links directly to the audio file, seat node or parent's any-child
channel before sampling the level again. A concurrent registration wakes
the set. Seat and child checks take the kernel lock outside the queue lock.

The sleeping reader waits on the set's channel. It registers its wait, collects
the announcements once more and looks for due work, answers and kicks under the
queue's lock. Anything later completes the wait. Its timer is the nearest of
`until`, the operations' deadlines and the expiry of a watched timerfd.

When the reader wakes, its system call is dispatched again. The queue keeps
what the call needs (the thread's wait ticket, the answer array and `until`),
so the batch is not read twice.

`EQ_ACCEPT` runs only while answers are being delivered. The child stays in the
backlog until its record is in the caller's memory. A descriptor nobody was
told about therefore never exists, and a cancelled or abandoned accept loses no
connection.

One call makes at most 32 attempts and moves about 256 KiB, then returns
`EQ_AGAIN`. If a reader leaves with an accept due but untried, the next one
keeps an attempt and a place in its array for it, so streams that are always
ready cannot shut out new connections.

### Locks and limits

`event_queues` (rank 40) guards the list of queues, `event_queue` (rank 41) one
queue's table and reader. Attempts, copies, epoll registration and wakes run
without them. See the [lock table](locking.md).

| Limit | Value |
| --- | --- |
| Queues | 24, and 8 per process |
| Operations per queue | 1024, 32 per page |
| Epoll instances, the queues' included | 32 |

## Not yet

- Connect, reads, writes, datagrams, Unix streams, timers, `EQ_CHILD`, repeated
  operations, linked operations and registered buffers. The design is in the
  branch `astra/event-queue-design`.
- Polling a queue's own descriptor. It reports `POLLERR`.
- Notices to a queue from another process.

## Tests

`scripts/test_event_queue.py` runs the operation table against random schedules
with an oracle, and checks the record layout in C (scope=model).
`tests/host/module_files_runtime_tests.cpp` compares desktop and native child
watches with poll, including a producer and a closing thread on a second
modeled CPU.
`tests/linux/event_queue.c` is a guest program: admission, streams, watches,
deadlines, closing, wakes from other threads, signals, fork, kills and an echo
server for 24 clients.
