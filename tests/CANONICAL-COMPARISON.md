# Canonical comparison — FAT12

The FAT specification defines the on-media format; Linux FAT, dosfstools and upstream ChaN FatFs provide complementary independent implementations. The native Common V2 provider remains the only implementation in the installed product. External tools are test oracles only.

## Verified observations

The previous released binaries (0.1.39) and new clean-media model and bidirectional exchange tests passed. The independent namespace test reported **7 of 7 corruptions missed** on the previous test revision. The provider returned a successful CHECK with zero errors in every case. The defect is in integrity/repair coverage, not an inability to read normal VFAT names.

| Case | Canonical reference | Native result |
|---|---|---|
| Duplicate short filename | dosfstools check_dir | missed |
| Illegal short filename | dosfstools bad_name / check_dir | missed |
| Broken LFN checksum | dosfstools lfn_add_slot / lfn_get | missed |
| Orphaned LFN slots | dosfstools lfn_check_orphaned | missed |
| Wrong dot and dotdot links | dosfstools handle_dot | both missed |
| Conflicting boot/root volume labels | dosfstools check_label | missed |

The test fixtures are retained as executable failing requirements. Initial canonical logs confirmed duplicate names, invalid short names, label conflicts and bad LFN checksum diagnostics. The LFN diagnostic may have a zero exit status in read-only fsck; the test now requires the specific message and verifies no image mutation for all seven cases.

## Other source-level differences

- Both providers use native FAT12/FAT16 BPB-derived cluster limits and the FatFs R0.16 patch-2 engine. Linux's fat12_ent_get and fat16_ent_get accept upper in-range links before their bad-cluster thresholds. The earlier upper-link fix is consistent with this implementation. dosfstools additionally avoids ambiguous geometry close to the FAT12/FAT16 cutover when formatting; a producer must distinguish format classification from conservative new-volume selection.
- Linux fat_set_state updates the boot-sector dirty byte for FAT12 and FAT16. Our FAT16 implements the FAT[1] clean-shutdown and hard-error bits, but the Linux boot-sector dirty convention is not implemented in either native provider. FAT12 must not invent FAT16 status bits.
- Linux supplies mount-time timezone policy through fat_tz_offset. The native Common V2 host contract does not currently carry an offset; the providers use deterministic civil-time conversion. This requires a shared host policy, not an on-disk format change.
- Linux includes optional DOS 1.x static geometry for 160/180/320/360 KiB BPB-less FAT12 floppies. The current BPB-based native FAT12 probe does not implement that historical profile.
- FatFs supports multiple logical volumes through FF_VOLUMES. Both native providers are configured for one active volume per loaded image. This is a runtime/session architecture limitation rather than an on-disk interoperability failure.
- dosfstools supplies a wider integrity and repair policy surface, including name repair, label reconciliation, explicit choice of FAT copy and optional best-effort deleted-file recovery. Current native mirror selection deliberately refuses ambiguous authorities; recovery choices must not silently destroy data.
- Native providers already support file and directory I/O, native format, metadata, allocation maps, defragmentation and growth planning, journal/foreign recovery, mirror repair, scrub, trim, and bad-cluster retirement. Kernel VFS or FUSE implementation features are not requirements of a freestanding .so.

## Source references

- Linux: https://github.com/torvalds/linux/blob/master/fs/fat/fatent.c
- Linux: https://github.com/torvalds/linux/blob/master/fs/fat/inode.c
- Linux: https://github.com/torvalds/linux/blob/master/fs/fat/misc.c
- Linux: https://github.com/torvalds/linux/blob/master/Documentation/filesystems/vfat.rst
- dosfstools: https://github.com/dosfstools/dosfstools/blob/master/src/check.c
- dosfstools: https://github.com/dosfstools/dosfstools/blob/master/src/lfn.c
- dosfstools: https://github.com/dosfstools/dosfstools/blob/master/src/fat.c
- dosfstools: https://github.com/dosfstools/dosfstools/blob/master/src/mkfs.fat.c
- ChaN: https://elm-chan.org/fsw/ff/doc/config.html

This is a focused source comparison plus independent media testing, not a proof that every line of every external implementation has been exhaustively compared. Production defects identified here require native fixes and new green qualification before claiming completion.

## Implemented after the differential audit

Native namespace detection and staged conservative repair now handle all seven corruption fixtures. Repaired media must pass an independent dosfstools check and a second idempotent repair. Invalid long-name sequences are removed while retaining the short alias and payload; recovery aliases are collision-checked. OEM multibyte names use the active native codepage. Both providers publish the classic extended-BPB dirty bit only on durable exclusive write leases, and clear it only after a clean check and flush. The mutable bit is excluded from native redo-journal identity. The four historical DOS 1.x floppy geometries are now parsed and mounted directly without modifying or synthesizing a BPB. The normal BPB parser rejects invalid media descriptors. The canonical provider-options suffix now supports host-selected civil-minus-UTC offset and explicit, independently validated repair mirror selection. The host applications must expose those settings when needed. Simultaneous mounts and deleted-file recovery remain separate outstanding runtime/recovery features. Release qualification determines the status of each exact commit.

## Multi-volume and deleted-file recovery

Eight independently saved active volume leases are supported; operations are serialized and handles remain generation-bound. Explicit Common V2 undelete reconstructs only an expressly accepted contiguous hypothesis, with every cluster independently free in all mirrors. It cannot reconstruct destroyed fragmented chains or guarantee previously overwritten data. Interrupted publication can leave orphan allocation. Actual UEFI qualification executes the embedded ELF with the pinned BOOT mapper and two disposable real EFI Block I/O devices, and checks resulting media independently. This is not a physical-hardware or Secure Boot enrollment claim.

## Native allocation, caching and recovery improvements

Version 0.1.44 incorporates independently implemented techniques compared with Linux FAT and mtools (bounded read-ahead, contiguous cluster I/O, allocation preflight and rollback, directory lookup/free-slot hints and mutable handle extent maps), plus dosfstools-style orphan graph reconstruction. The on-media FAT representation and canonical Common V2 ABI are unchanged. The provider still serializes operations under the exclusive lease gate. Eight-sector FAT read-ahead is operation-local and falls back to the exact sector on speculative read failure. Positive directory cache entries are bounded, mount-local, and revalidated; namespace edits invalidate them. Free-slot hints are candidates only and are verified before use. Writable handle link maps are discarded before mutation. Allocation pagination reuses a validated integrity result only under an exclusive lease and invalidates it on writes or detach; explicit CHECK always reads the medium.

File growth is preflighted in clusters. Ordinary capacity failure leaves the original length and allocation unchanged. A clean shortfall rolls back an unused extension; a handle may report the actual partial payload already written. Hard media I/O errors fault the lease rather than promising atomic rollback of uncertain writes. Contiguous data transfers aggregate at most 64 KiB per operation. The graph recovery algorithm cuts only edges leaving orphan clusters, first visits chain heads, then cycles, and claims each orphan cluster exactly once. It refuses ambiguous mirrors or damage to the live namespace. Orphan reconstruction is not a journaled atomic transaction; interrupted publication may leave separately recoverable orphan chains.

The independent hosted and embedded-profile tests verify no-space no-mutation, rejection of live cycles, orphan recovery with payload preservation, cache invalidation after rename/delete/recreate and mutable handle resize, and transaction counts. Eight contiguous clusters are read and written in one payload transfer each in the tested geometry, rather than one per cluster; a repeated directory lookup uses 3 host reads compared with 7 for a cold lookup. These are callback-count measurements, not physical device throughput benchmarks. OVMF runtime, canonical media checking and packaging remain mandatory release gates.

## Additional canonical repair parity (0.1.45)

A valid redundant FAT header now permits probe and a maintenance-only mount when the primary header is invalid. CHECK and explicit REPAIR remain available; normal operations are quarantined until remount. The complete allocation/ownership scan selects authority, never the header alone. BPB-less DOS 1.x also accepts one valid header for each of its four precisely validated historical geometries, uses the known media descriptor for mirror repair, and never changes bootstrap bytes. Both damaged headers remain a refusal. Directory size and upper cluster metadata are cleared only after ownership validation. A missing or invalid root label is reconciled to NO NAME; the first valid root label wins over extra labels with no allocated payload. Complete structurally valid VFAT sequences with at least one matching checksum are preserved while redundant checksum, type and start-cluster fields are corrected; an entirely unmatched sequence remains ambiguous. Thirteen independent fixtures, including payload preservation and idempotent repair, are required alongside the canonical read-only oracle and the existing release gates.

All four historical BPB-less geometry fixtures additionally exercise a damaged primary FAT, read-only refusal to repair, explicit writable repair, preservation of existing files and bootstrap bytes, and rejection when both headers are invalid.
