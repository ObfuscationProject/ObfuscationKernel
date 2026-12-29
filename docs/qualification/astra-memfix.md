# Memory promises, spawn and short I/O

## Hosted coverage

The pool model reserves 768 of 1,024 frames with a 256-frame kernel
reserve and lending enabled. It admits 256 one-page object runs. The
next object, direct frame and contiguous requests fail. All 768 commits
still succeed, including after rollback and a temporary loan. The cache
model checks clean eviction for a reservation and an object, retaining
dirty, pinned and busy pages. The VM model injects a failed mapping
update under pressure and exhausts the quota for a private copy.

The x86_64 exec model supplies a single 64 MiB host array to the boot
allocator. It uses the firmware quota calculation, actual process storage,
fixture entry stacks and a mock translation backend. The sample below
holds eight two-thread images, each with a cold 4 MiB anonymous mapping.

| Quantity | 4 KiB frames |
|---|---:|
| Supplied | 16,384 |
| Managed after metadata | 16,287 |
| Free at pool activation | 16,212 |
| Kernel reserve at activation | 1,013 |
| User quota | 15,199 |
| Resident native user pages | 24 |
| Deferred promises | 8,312 |
| Native pool objects | 160 |
| Physically free | 15,988 |
| Free less promises | 7,676 |

With those groups live, a worker holds the second model CPU across each
vfork. The test checks the supplied stack, copied VM, caller exclusion,
failed exec, successful exec and exit without exec. The loan test changes
the observed generation to exercise the procfs fallback. The I/O model
uses a 512 MiB vector with only a 4 KiB result, then checks EOF, faults
within and between vectors, partial writes and offsets. The exec model
checks that a short kernel access commits just one anonymous page.

## Guest checks

Build all ten profiles and refresh the paired OS SDK. Check standalone
boot and the 64 MiB distribution image, including desktop process startup.
Measure the actual firmware exclusions, linked image, stacks and page
tables. Exercise cold mappings crossing leaf boundaries with pressure
from objects, shared files and durable ext4. Check writes after fork and
clean eviction during storage activity, including suspended checkpoints.

On SMP, repeat vfork, posix_spawn, system and popen with a busy sibling.
Check child stack and parent return ordering, and sample procfs through
exec and exit. With enough RAM for a 512 MiB promise, compare resident
counts before and after a 4 KiB file read into that buffer. Use a smaller
admitted mapping on the 64 MiB guest.
