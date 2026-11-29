# FAT12 single authoritative filesystem API

Applications and BOOT use `infiltrator_filesystem_api_v2`, defined by
Common's `infiltratr/filesystem_module_v2.h`. The module supplies probe,
mount, directory and file operations, formatting, integrity checking and
native FAT repair. BOOT supplies a read-only host. The canonical Common V2
DEFRAG group supplies extent mapping, planning, execution, verification,
recovery and plan release; no separate Defragmenter ABI is exported.

The production read/write/format engine is the single FatFs implementation.
The Common adapter calls its internal operations directly. The bounded
FAT12 geometry and FAT mirror scanner remains solely for independent
consistency validation and restricted secondary FAT repair; the previous
8.3 directory/file reader and its export have been deleted.

The module permits up to **eight active mounted volumes per loaded image**.
Operations are serialized by the provider gate and each volume retains independent
engine, codepage, cache, open-handle and directory state. Mutations require host-verified exclusive media ownership.
Blank-device formatting requires an explicitly verified logical sector size.
Formatting is not atomic on failure. Mirror repair requires an independently
consistent FAT copy and refuses ambiguous differing consistent copies.
Native chain repair and lost-chain recovery operate under an exclusive,
durable host lease and reject ambiguous or unsupported repairs.

Generic kernel VFS execution and complete power-failure recovery are independent **unfinished** engineering goals.

For FAT12 formatting, allocation-unit selection trials are *non-destructive* and
bounded, probing FAT12's strict cluster-count threshold before any actual media
write. The engine can choose 64 KiB clusters for a 255 MiB FAT12 partition
without silently formatting it as FAT16. The 255 MiB image is tested in CI.

## Native kernel integration boundary

The installed `/System/Filesystems/FAT12.so` is the canonical filesystem engine.
A kernel-owned generic loader must validate and load this exact ELF artifact,
execute the canonical `infiltrator_filesystem_api_v2` interface in kernel
context, provide bounded partition-relative block I/O and translate the API
into native VFS operations. No userspace filesystem transport or parallel
FAT12 reader is permitted. The legacy kernel-specific filesystem module is
transitional; the direct ELF loader and full kernel mount qualification remain
unfinished.

Formatting continues to be performed only by the canonical SO, under
exclusive media ownership and the existing physical-removable-media safety
checks. Normal mounting must never format any medium.

## Native compatibility limits

Cluster links are valid from 2 through the BPB-derived maximum, including
0xFF0–0xFF5 when within the volume. Bad (0xFF7), EOC (0xFF8–0xFFF), and
out-of-domain reserved values remain distinct. Older DOS implementations may
not support geometries near the FAT12/FAT16 threshold.

FAT has no stored timezone. Common V2 carries UTC epoch nanoseconds; the
provider defaults to a deterministic UTC civil-time mapping. The optional
provider configuration below selects the civil-time offset explicitly,
without changing the FAT on-media representation or field precision.

## Canonical Common V2 mount options

With the Common V2 provider-options suffix, set `options_format_id` to `fat12` and supply 16 native-endian bytes: four 32-bit words: version (1), signed civil-minus-UTC minutes (-1440 through 1440, default 0), repair FAT copy (0 automatic or 1-based copy number), reserved zero. The provider validates and copies these settings before mounting or formatting. On-media timestamps use the selected civil time; metadata remains UTC Unix epoch nanoseconds. The setting is fixed for the mount (no implicit host timezone or DST guess). Explicit repair selection is opt-in and the selected copy must pass independent allocation ownership checks. Without a selection, different consistent FAT copies remain an error. The provider never silently chooses one. No legacy ABI or runtime dependency is introduced.

## Explicit deleted-file recovery

The canonical `infiltratr/filesystem_deleted_v2.h` suffix exposes `next` and `restore` through the VOLUME group. Enumerate deleted regular-file candidates in a specified live directory. The returned cookie and fingerprint are valid only for the current mounted generation and unmodified directory. `restore` requires an explicit new 8.3 basename and the contiguous-hypothesis flag. It rejects existing names, stale records and occupied clusters. The original fragmented chain cannot be inferred from deleted FAT entries, and free data may already have been overwritten. The provider never promises historical payload authenticity. Recovery restores allocation before publishing the directory entry; interrupted publication may leave an orphan chain. The host must enforce exclusive durable ownership.
