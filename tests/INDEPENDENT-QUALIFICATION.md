# Independent qualification contract

The new black-box suite is deliberately separate from the original regression suite. It loads the actual Common V2 shared object and uses a deterministic model of file content, an independent BPB/FAT decoder, raw payload comparison, complete paged allocation maps, physical extent validation, remounts and read-only enforcement. It runs 160 mixed create/write/truncate/rename/delete/handle operations with repeated consistency and byte checks.

`make check` runs the new suite **and** the existing qualification regressions. `make interoperability` adds bidirectional dosfstools/mtools exchange using disposable regular files; those tools are test oracles only and are not runtime dependencies. A failing test must block qualification, not be weakened to accommodate the provider.

Existing targeted repair, power-loss, firmware, format-profile and packaging checks are retained until independently rewritten with equivalent or stronger coverage. No separate kernel or firmware driver is used by the new suite.

## Differential corruption audit

`make namespace-audit` constructs seven independent damaged images: duplicate or illegal short names, broken long-name checksum or orphan slots, bad dot and dotdot links, and mismatched boot/root labels. The native checker must detect each without modifying the image; dosfstools independently checks the identical bytes. Missed defects are failures, not skips. The namespace audit is separate from the clean-media release qualification while native namespace repairs are being evaluated. The CI workflow records the audit separately and does not disguise failures.
