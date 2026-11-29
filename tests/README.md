# FAT12 independent qualification

The previous tests/qualification.c and oracle.py implementations have been retired. The new qualify_fat.c model validates raw native directories, FAT entries and mirror accounting, lifecycle, maintenance, handles, recovery, exhaustion and eight independent concurrently mounted volumes. The independent canonical script reconstructs its own images using dosfstools and mtools, validates payloads across damaged namespace repair and tests both directions of exchange. Firmware and packaging jobs remain distinct integration oracles; these are not production filesystem implementations.

Run make check, make qualify-new stress-new concurrent-new exchange-new, and make namespace-audit. The release process still requires package, original firmware loader/OVMF and independent media gates.
