# Source and licence provenance

Original: https://github.com/Infiltrator-Projects/Filesystems
Pinned source commit: d7a572dcd0d11f7bc69cc05e09e3e944be747838
Target variant: FAT12
Historical import on an isolated migration branch; the initial imported snapshot was not a qualified standalone driver. The independent [v1.0.0 runtime](https://github.com/Infiltrator-Projects/Filesystem-FAT12/releases/tag/v1.0.0) is now published.

This is a full, untrimmed source copy. It includes the existing Linux,
TianoCore EDK2, FatFs, Common, and defragmentation sources as found in the
pinned source, with their licence and attribution notices preserved.
Common was copied from the pinned Git submodule into an ordinary directory.
Existing Filesystems files and Defragmenter were not modified.

No published package should install this snapshot as an independent
FAT12 driver until one-variant builds, independent validation,
provenance audits and installation ownership transitions are complete.
