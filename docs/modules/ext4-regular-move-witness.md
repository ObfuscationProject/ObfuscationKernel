# Bounded regular-move witness

`Ext4RegularMoveWitnessCodec` in `include/ok/fs/ext4/dir.hpp` records
the old bytes needed to reverse a [planned move](ext4-cross-parent-regular-move.md).
The [writer](ext4-regular-move-transaction.md) handles journal I/O.

The descriptor extension uses the distinct `OKMVW001` marker at byte 128.
Three through five distinct canonical home targets, both parent identities,
the file identity, all three generations, event time and both names are stored
explicitly. Full old-block CRCs and canonical maximal runs of changed old bytes
reconstruct the complete before images from the checked after images.

Version 1 has 700 bytes for patches at offsets
320 through 1019. Each run has five bytes of overhead. Version 2 applies
when either name exceeds 31 bytes. Each extra name byte reduces the
patch budget by one. A run can encode zeros by length or refer to bytes
of the source name. See `ext4_checked::WitnessNames` in `layout.hpp`.
Overflow leaves the descriptor unchanged.
Unused header fields, tag padding, name padding and trailing bytes are zero.
Encode copies names and preserves the descriptor on every error. Decode names
borrow immutable descriptor storage. Oversized spans and overlapping input or
output storage are refused before reset; subsequent failures clear the witness.
Partly decoded blocks carry no I/O authority.

The codec preserves the existing tag region and outer CRC field. A journal
writer must construct exact tags and recompute the outer JBD2 CRC after encoding.
A cold verifier must validate that CRC and payload CRCs, recompute the complete
planner from the reconstructed before view, compare every target and after image,
and compare a canonical re-encoding. A checksum is not device provenance or a
substitute for those checks. Marker absence or refusal must not select another
recovery family. See [cold recovery](ext4-regular-move-recovery.md).

`tests/host/ext4_regular_move_witness_tests.cpp` covers three home counts, full preimage reconstruction,
unchanged-byte corruption, metadata and name bounds, reserved bytes, malformed
patches, duplicate targets, capacity refusal, alias refusal without input mutation,
and copied encoder names.
