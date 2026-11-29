# Independent qualification contract

The new black-box suite is deliberately separate from the original regression suite. It loads the actual Common V2 shared object and uses a deterministic model of file content, an independent BPB/FAT decoder, raw payload comparison, complete paged allocation maps, physical extent validation, remounts and read-only enforcement. It runs 160 mixed create/write/truncate/rename/delete/handle operations with repeated consistency and byte checks.

`make check` runs the new suite **and** the existing qualification regressions. `make interoperability` adds bidirectional dosfstools/mtools exchange using disposable regular files; those tools are test oracles only and are not runtime dependencies. A failing test must block qualification, not be weakened to accommodate the provider.

Existing targeted repair, power-loss, firmware, format-profile and packaging checks are retained until independently rewritten with equivalent or stronger coverage. No separate kernel or firmware driver is used by the new suite.

## Differential corruption audit

`make namespace-audit` constructs seven independent damaged images: duplicate or illegal short names, broken long-name checksum or orphan slots, bad dot and dotdot links, and mismatched boot/root labels. The native checker must detect each without modifying the image; dosfstools independently checks the identical bytes. Missed defects are failures, not skips. The namespace audit is a separate required release job. Publication requires its success as well as clean-media, package and embedded firmware qualification. The canonical oracle requires the specific diagnostic, including nonfatal VFAT diagnostics, rather than relying solely on fsck.fat exit status.

## Maintenance and firmware profile

The independent harness also checks declared and absent capabilities, raw timestamp fields, persistent attributes and labels, actual fragmented-file compaction under both policies, post-relocation payload and allocation invariants, mirror corruption with independent source selection, scrub, trim of free-only ranges, native bad-cluster retirement and 4 KiB host access. The old separate-driver workflow is replaced by a test of the exact embedded Common V2 firmware ELF, using a hosted callback shim; this is not a claim of execution under UEFI itself.

The independent harness now exercises interleaved simultaneous volumes and persistent handles, explicit deleted-file recovery and allocation accounting after restoration. A separate mandatory OVMF test loads the exact firmware ELF with BOOT's actual authenticated mapper, performs Common V2 operations against real EFI Block I/O devices, and checks the resulting media with dosfstools and mtools. Physical hardware and platform Secure Boot qualification remain distinct.
