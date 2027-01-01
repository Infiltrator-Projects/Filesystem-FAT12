# Filesystem-FAT12

## Offline engineering handbook

The [FAT12 handbook](docs/FAT12.pdf) explores **Packed cluster chains**. Its 43 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [f5a571965c08](https://github.com/Infiltrator-Projects/Filesystem-FAT12/tree/f5a571965c08ff0fe8a810905cb155fe9fd3a41d). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/FAT12.pdf
cd study
unzip -q workshop.zip
sh run.sh
python3 construct.py empty
python3 construct.py example
cmp example.img specimen.img
```

The Python constructors use the recorded sector placements for this example. The separate compiled exercise calculates the layout through the formatter. Both work on new regular files without network access. See `START.txt` and `ORIGIN` in the attachment for prerequisites and source revisions.

## Mandatory original operating-system compatibility

**Modern implementation; original filesystem behaviour; complete native compatibility.** This is a binding engineering requirement for this provider, not a claim that qualification is already complete.

- The authoritative target is the original on-disk format and the original operating system(s) for each supported historical version and variant. Use original specifications, manuals, reference implementations and observed original-system behaviour; a modern driver or utility is an independent oracle, not a substitute for the original system.
- Media created or modified by the Common V2 provider must be recognised and usable by the original system, and original-system media must be usable by the provider. Verify bidirectional creation, reading, writing, modification, remounting and native checking/repair wherever applicable. For non-file formats, apply the equivalent native lifecycle and semantics.
- Preserve native signatures, structures, allocation rules, metadata, names, limits, feature flags, ordering, recovery semantics and variant boundaries. Implement every applicable original feature; do not invent unsupported features or silently substitute another format. Default to the original-compatible profile; later legitimate native variants must be explicitly selected where necessary.
- Better algorithms, caching, memory management, indexing, allocation and defragmentation are encouraged only when their externally observable behaviour and resulting media remain fully compatible. No private on-disk journals, reserved-field markers, proprietary extensions or modernised format semantics. Do not consume reserved space contrary to original rules.
- The production implementation remains the canonical Common V2 shared object; no kernel VFS/FUSE, external formatter or alternate production engine may substitute for it. External implementations may be used as independent test oracles only.
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, geometry, exact source revision, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


## 1. Purpose and format scope

Microsoft FAT12, with packed 12-bit allocation entries and fixed root directory. This repository owns the format-specific implementation of `FAT12.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Classify by data-cluster count below 4,085, not by the text label in the boot sector. Derive the data region from BPB geometry, FAT sizes and the fixed-root region. Packed entries can straddle bytes and sectors; updating one must preserve neighbouring bits. Directory chains, file lengths, cluster ownership and redundant tables must be consistent.

## 3. Common V2 implementation and capabilities

Common V2 covers filesystem read/write, volume query, sync, integrity checks, exclusive mirror repair and explicitly sized formatting through the selected FAT engine. Native namespace and capacity errors must not be collapsed into format rejection. BOOT uses the same SO through a bounded read-only host; relocation and recovery are exposed through the Common V2 DEFRAG group; each operation requires its applicable host contract. The canonical entry point is `infiltrator_filesystem_api_v2`. Consumers must negotiate the actual profile and operation masks and use bounded, partition-relative host I/O. A source-level callback does not by itself establish that every format variant or host profile is qualified.

The native allocation domain is derived from the BPB cluster count. At maximum FAT12 geometry, cluster numbers through `0xFF5` are valid links; out-of-domain reserved markers, bad clusters and end-of-chain markers are distinguished.

## 4. Integrity, mutation, allocation and recovery

FAT has no general native journal. Relocation and application-managed recovery must preserve cluster chains, directory start references, FAT copies and payload identity. Do not infer arbitrary power-loss durability or generic kernel-side SO mounting from a successful fixture. For destructive operations, require the applicable exclusive writable host, durability contract and format-specific validation. Never silently substitute a kernel or FUSE driver or treat a rejected or unavailable operation as success. Preserve original disk-format semantics; relocation and recovery are separate from ordinary file I/O.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/FAT12.so` and `/System/Resources/Manuals/Filesystems/FAT12.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-FAT12/actions/runs/45519927956) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-FAT12/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Provider implementation](native/filesystems/fat12/portable/fat12_portable_module.c)
- [Native design or source provenance](native/filesystems/fat12/DESIGN.md)
- [Migration and source history](MIGRATION-PROVENANCE.md)
- [Earlier compact edition drawing source](docs/FAT12.pdfstreams) and [PDF](docs/FAT12.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)
- [API](docs/API.md)
- [Validation](docs/VALIDATION.md)
- [One-module architecture](docs/ONE_MODULE_END_STATE.md)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/FAT12-TECHNICAL-REFERENCE.md) is the unified technical manual; worked examples are integrated into the appropriate chapters.

The hosted module, firmware carrier and native installer compile from the same pinned Libraries gitlink. The normal build initialises it. GitHub source archives fetch the identical commit recorded in `standalone/COMMON_REVISION`.

## Version 1.0.0 — qualified native scope

The replacement model in tests/qualify_fat.c and rewritten independent canonical exchange and corruption oracle replace the retired monolithic test program. Firmware-loader and package integration gates remain separately mandatory. The namespace checker now uses a one-bit visitation map, demand-sized directory queue and bounded batched reads. On the same 71-directory fixture, peak additional host allocation fell from 34,523 to 10,263 bytes (70.3%); host reads remained 3,591. Run 46252593143 established 200,000 model operations, eight independent concurrent mounts and 16,000 operations, 512/4096-byte host sectors, native media exchange and OVMF execution. The final replacement suite and exact merged revision must pass their own release gates. Supported FAT12 native semantics are unchanged; actual physical power-loss endurance, unusual OEM media beyond qualified fixtures and deployed BOOT/consumer integration remain separate. Release artifacts are the generic amd64 DEB and source-first native RUN, not a kernel driver or FUSE implementation.

## Implementation completion

**Implementation complete — [v1.0.0 published](https://github.com/Infiltrator-Projects/Filesystem-FAT12/releases/tag/v1.0.0).** The release contains the amd64 DEB and source-first native RUN; subsequent changes and additional test scope require separate qualification. Native FAT12 and applicable Common V2 operations define the scope. The rename wrapper preserves native FatFs errors, host read failures, invalid ancestry and corrupt directory chains; an existing destination is not replaced. The padded-table maintenance changes retain the BPB-defined physical mirror stride while bounding working storage to the live allocation domain. No POSIX links, sparse files, journalling, snapshots or Unix permissions are required. Physical qualification and further optimisation do not extend the implementation scope.

### Native installation boundary

The released RUN executes the revision-pinned shell packager. Compilation and packaging use `/Temporary`; no Python interpreter, profiling workload, functional test executable or test-media creation runs during installation. Native optimisation retains `-O3`, native CPU tuning and LTO; PGO is disabled because it requires execution of a training workload. CI separately qualifies the actual package and provider. The existing Python qualification tools are development-only.
