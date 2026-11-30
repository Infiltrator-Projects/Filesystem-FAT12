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

## Original DOS naming and explicit VFAT

New names default to lossless OEM 8.3 directory entries, with uppercase on-media names, zero NT lowercase flags and no LFN records. DOS device names are rejected. Existing foreign VFAT entries remain readable and writable by their existing names. To create native Windows 95+ LFNs explicitly, use the 16-byte provider options block with version 3 and word 3 (zero-based) set to 1; zero selects original DOS. The same version is accepted with the 28-byte format-only geometry suffix. No naming policy is recorded on disk; each mount selects it independently. Existing version 1 and 2 options retain their layout and use original DOS naming.

## Canonical Common V2 mount options

With the Common V2 provider-options suffix, set `options_format_id` to `fat12` and supply 16 native-endian bytes: four 32-bit words: version (1), signed civil-minus-UTC minutes (-1440 through 1440, default 0), repair FAT copy (0 automatic or 1-based copy number), reserved zero. The provider validates and copies these settings before mounting or formatting. On-media timestamps use the selected civil time; metadata remains UTC Unix epoch nanoseconds. The setting is fixed for the mount (no implicit host timezone or DST guess). Explicit repair selection is opt-in and the selected copy must pass independent allocation ownership checks. Without a selection, different consistent FAT copies remain an error. The provider never silently chooses one. No legacy ABI or runtime dependency is introduced.

## Explicit deleted-file recovery

The canonical `infiltratr/filesystem_deleted_v2.h` suffix exposes `next` and `restore` through the VOLUME group. Enumerate deleted regular-file candidates in a specified live directory. The returned cookie and fingerprint are valid only for the current mounted generation and unmodified directory. `restore` requires an explicit new 8.3 basename and the contiguous-hypothesis flag. It rejects existing names, stale records and occupied clusters. The original fragmented chain cannot be inferred from deleted FAT entries, and free data may already have been overwritten. The provider never promises historical payload authenticity. Recovery restores allocation before publishing the directory entry; interrupted publication may leave an orphan chain. The host must enforce exclusive durable ownership.

## Native allocation, caching and recovery improvements

Version 0.1.44 incorporates independently implemented techniques compared with Linux FAT and mtools (bounded read-ahead, contiguous cluster I/O, allocation preflight and rollback, directory lookup/free-slot hints and mutable handle extent maps), plus dosfstools-style orphan graph reconstruction. The on-media FAT representation and canonical Common V2 ABI are unchanged. The provider still serializes operations under the exclusive lease gate. Eight-sector FAT read-ahead is operation-local and falls back to the exact sector on speculative read failure. Positive directory cache entries are bounded, mount-local, and revalidated; namespace edits invalidate them. Free-slot hints are candidates only and are verified before use. Writable handle link maps are discarded before mutation. Allocation pagination reuses a validated integrity result only under an exclusive lease and invalidates it on writes or detach; explicit CHECK always reads the medium.

File growth is preflighted in clusters. Ordinary capacity failure leaves the original length and allocation unchanged. A clean shortfall rolls back an unused extension; a handle may report the actual partial payload already written. Hard media I/O errors fault the lease rather than promising atomic rollback of uncertain writes. Contiguous data transfers aggregate at most 64 KiB per operation. The graph recovery algorithm cuts only edges leaving orphan clusters, first visits chain heads, then cycles, and claims each orphan cluster exactly once. It refuses ambiguous mirrors or damage to the live namespace. Orphan reconstruction is not a journaled atomic transaction; interrupted publication may leave separately recoverable orphan chains.

The independent hosted and embedded-profile tests verify no-space no-mutation, rejection of live cycles, orphan recovery with payload preservation, cache invalidation after rename/delete/recreate and mutable handle resize, and transaction counts. Eight contiguous clusters are read and written in one payload transfer each in the tested geometry, rather than one per cluster; a repeated directory lookup uses 3 host reads compared with 7 for a cold lookup. These are callback-count measurements, not physical device throughput benchmarks. OVMF runtime, canonical media checking and packaging remain mandatory release gates.

### Explicit native formatting geometry

For VOLUME.format only, the provider also accepts a 28-byte Common V2 options block (seven native-endian 32-bit words): version 2, signed civil-minus-UTC minutes, repair FAT copy, reserved zero, allocation unit in bytes, root directory entry count, FAT copy count. Zero in any of the final three fields selects the normal default. Units must be a power of two between one logical sector and 32768 bytes; root entries must occupy complete sectors, at most 32768 entries; one through four FAT copies are supported. The preview must match every nonzero explicit choice before media mutation. Standard floppy geometries retain their canonical BPBs and reject incompatible explicit choices. Version 1 mount options remain unchanged. The format profile describes a supported default rather than a fixed required volume size; exact geometry is validated before formatting.

Ordered FAT relocation, chain repair, orphan recovery and retirement can operate through a matching logical sector transport even on larger physical sectors. The redo transaction protocol is used only where the physical sector contract permits its separate commit records; a clean journal on 512e media uses the ordered relocation path. Pending legacy journal records still require the original safe replay geometry. All configured FAT copies participate in relocation transaction validation and checkpointing. Ordinary ordered maintenance does not claim failure-atomic media writes.

### Native fixed-layout volume resize

Common V2 VOLUME.resize changes the managed BPB length within the authenticated host extent. It requires a clean exclusive mounted volume without open handles or relocation plans. The FAT width, allocation-unit size, root directory and FAT offsets remain unchanged. Shrinking refuses allocated or retired clusters above the requested boundary; growth initializes newly exposed entries only if the existing FAT capacity is sufficient. The host, not the provider, owns partition table changes. Fixed historical floppy layouts and resizing that would require shifting the data region or changing the FAT width are unsupported. Journal-bearing media require equal logical and physical sectors for the old/new identity transition; legacy FAT without a journal uses durable ordered BPB publication. No whole-device power-loss atomicity is claimed.

### Format-time media qualification

FORMAT_PROFILE.get_choice advertises IFS_FS_FORMAT_SCAN_BAD_UNITS. When explicitly requested, VOLUME.format reads every allocation unit of the previewed native geometry, retries failed reads once and records confirmed unreadable clusters. Cancellation during the scan leaves the original media untouched. The new boot sector is withheld while the freshly created FAT copies are marked and verified; only then is the BPB published. The operation does not assume physical power-loss atomicity. Unknown format flags are rejected.

The Common V2 handle append suffix resolves EOF and writes under the provider operation gate, using native capacity preflight, durable sync and actual partial-write accounting. It does not emulate append using separate consumer stat/write operations.
