# Cross-parent regular move integration model

`tests/host/ext4_regular_move_integration_tests.cpp` uses a 32 MiB
fixture after directory creation and a populated-directory rename.
It moves the 4 KiB file with inode 12 from root `seed` to directory 14 `moved.txt`, preserving its
generation, allocation, link count and all file data. It covers every whole
old/new home combination, publication and completion write/FLUSH failures,
partial writes, unknown witnesses, corrupt records and snapshot drift.

After completion it separately mounts the empty-head state and renames the
populated parent to `files-archive`, checking retained Node/name identities
and content. This is a transport/device model and a mounted directory rename;
the file move itself is not a mounted VFS operation or native application.
All model power losses are synthetic and do not assert hardware durability.

See the [mounted operation](ext4-regular-move-mounted.md) for VFS
publication and the lifetime of open files.
