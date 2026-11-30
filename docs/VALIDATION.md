# Filesystem-FAT12 validation and release criteria

Current qualification is governed by the [release workflow](../.github/workflows/release.yml). The native installer downloads its exact Git revision; historical BUILD-INFO and separate-driver evidence do not define the present package.

**Completion standard:** [one FAT12.so shared across all consumers](ONE_MODULE_END_STATE.md), not merely independent tests of three binaries. Native read/write/format and each claimed Common V2 defragmentation operation, real BOOT `.so` loading and kernel mount/root behavior must pass independently. The Boot ELF/UEFI shared-object bridge is tested separately with real Linux handoff; the generic kernel SO loader is still unimplemented.

## Evidence separation

1. Source copied: import hash, local source files and preserved notices, but NO functional qualification.
2. Build: native compiler produces an ELF DYN `FAT12.so` with no unexpected dynamic dependencies.
3. ABI: correct width metadata, sole canonical Common V2 filesystem ABI and firmware profile, validated IFSBOOT1 manifest, no substitution by another format.
4. Fixture: the current `tests/qualify_fat.c` model and independent exchange/corruption oracle exercise the exact standalone shared object. Earlier fixture names below are historical evidence.
5. Integration: Defragmenter uses the Common V2 provider to map, relocate and recover disposable independently formatted FAT images, including interrupted-journal stages and independent post-verification.
6. Packaging: inspect exact owned paths in the Debian archive; install the native `.run`, verify native package version, source revision, build profile and module/PDF SHA-256, and ensure the other format remains unchanged.
7. Hardware: physical removable media, supported distributions/kernels and actual UEFI firmware testing. CI and QEMU are not substitutes for hardware evidence.

## Boot consumer qualification (0.1.5)

The exact Boot v0.1.38 implementation is checked out at its immutable commit;
only its FAT16-specific fixture naming and FAT12 geometry are adapted, never its
production ELF loader or UEFI adapter. Both portable and aggressively optimized
FAT12.so must pass the released loader's malformed-ELF, relative-relocation,
partition-relative read-only, and actual OVMF Linux kernel/initramfs handoff
tests. A missing or corrupt FAT12.so must not silently fall back to firmware FAT.
The released kernel-specific KO and standalone EFI remain separate transitional
artifacts; these tests do not establish native physical Secure Boot signing.

## Native PGO qualification

The aggressive native installer compiles a temporary instrumented shared object and trains it with the fragmented-file read fixture and the formatting, writing and metadata fixture on a disposable regular-file image. A nonempty measured GCC profile is mandatory before rebuilding with PGO; only the temporary training object may link the host profiling runtime. The final -O3, CPU-native, LTO and trained-PGO module must retain freestanding -nostdlib linkage, zero dynamic dependencies and its exact FAT ABI identity.

The training data does not cover every defragmentation or crash-recovery path, and successful optimisation flags do not establish a measured performance improvement.

## CI contract

Run `make check`, `make release`, inspect the resulting package, invoke `.run --profile aggressive --system-package-mode` in a disposable Ubuntu runner, and independently verify installed ABI and package ownership. Publishing is permitted only after the successful release-job gate on the exact main commit. GitHub release source ZIP is automatic with the version tag and is not a third uploaded asset.

## Outstanding confidence limits

The first standalone package covers only the shared object, not independent `.ko` or `.efi` install/boot. Broad fuzzing of malformed BPBs, interrupted media writes, durability under physical power loss, alignment/geometry variations, cross-architecture support and exact Defragmenter release pairing remain separate gates. Do not label these fully qualified merely from a green compilation workflow.

## Upper allocation-domain regression (0.1.38)

The production module test constructs an independent 4,084-data-cluster
volume with directory and regular-file links in 0xFF0–0xFF5. It checks
mount, integrity, file and directory extent maps, allocation state, native
relocation planning, and persistent-handle payload reads at the boundary.
Qualification is established by the exact-commit workflow, not this text.

## Version 1.0.0 — qualified native scope

The replacement model in tests/qualify_fat.c and rewritten independent canonical exchange and corruption oracle replace the retired monolithic test program. Firmware-loader and package integration gates remain separately mandatory. The namespace checker now uses a one-bit visitation map, demand-sized directory queue and bounded batched reads. On the same 71-directory fixture, peak additional host allocation fell from 34,523 to 10,263 bytes (70.3%); host reads remained 3,591. Run 46252593143 established 200,000 model operations, eight independent concurrent mounts and 16,000 operations, 512/4096-byte host sectors, native media exchange and OVMF execution. The [v1.0.0 release](https://github.com/Infiltrator-Projects/Filesystem-FAT12/releases/tag/v1.0.0) is published; subsequent revisions require their own release gates. Supported FAT12 native semantics are unchanged; actual physical power-loss endurance, unusual OEM media beyond qualified fixtures and deployed BOOT/consumer integration remain separate. Release artifacts are the generic amd64 DEB and source-first native RUN, not a kernel driver or FUSE implementation.
