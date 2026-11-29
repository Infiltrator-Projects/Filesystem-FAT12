# FAT qualification specification

Only the public Common V2 ABI is used. The tests are new black-box workloads, not a port of the prior regression harness. A bounded memory-backed device rejects every out-of-range or unaligned request. An independent BPB/FAT decoder checks allocation, FAT copies and physical payload extents.

Required gates: native format/probe and rejection of other widths; 512-byte and 4096-byte media; nested namespace, file lifecycle, metadata, labels, persistent handles, read-only enforcement; deterministic 360-operation model with periodic remount and independent allocation checks; deleted-file restoration and no-space preservation; multi-volume isolation; actual two-policy defragmentation, physical extent compaction, payload preservation, scrub, trim and offline bad-cluster retirement; injected read failure; hand-built FAT12/FAT16 maximum-cluster and transition fixtures, plus all four BPB-less DOS 1.x geometries with mirror repair; bidirectional mtools/dosfstools exchange; thirteen independently manufactured corruption scenarios with explicit external diagnostics, all payloads checked by an independent raw chain reader, clean recheck and idempotent repair; actual BOOT-mapped firmware execution; package and source archive validation.

The product build and native PGO pass use the hosted workload without requiring external filesystem tools. External tools are required for CI exchange and corruption gates only.

Qualification failures must block publication. This first replacement does not yet cover every fault-injection boundary, all remaining format edge cases, concurrent stress, or the complete relocation/recovery state space. Those require further independent cases; a green run is not evidence of untested behavior.
