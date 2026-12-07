# FAT12 source ownership

The independent FAT12 Common V2 provider is the sole filesystem implementation used by Defragmenter and the hosted/embedded firmware profiles. Its source is in `module/` and `portable/` under this directory. No other FAT repository supplies filesystem code. The canonical Common V2 contract is obtained from the pinned Libraries dependency.

The separate Linux namespace adapter in `linux/` and optional EDK II driver in `efi/` have FAT12-specific source files and build only FAT12. They are not substitutes for the production Common V2 SO. The retired process-host defragmentation implementation has been removed; the live provider owns native relocation and recovery.

See the [repository README](../../../README.md) and [technical reference](../../../docs/FAT12-TECHNICAL-REFERENCE.md) for the active build and on-disk contracts.
