# Stock HAL receiver sequence notes (note 190)

Extracted from `libcam.halsensor.so` (Android 11 stock `vendor_b`). Raw per-function disassembly `.txt` dumps were moved out of the clean kernel tree; see `TABLE.md` and `ANALOG.md` here for the decoded sequences and register tables.

## What the disassembly says about the bases

The binary holds **no physical address**: a scan of the whole file for the little-endian words
`0x001a040000`, `0x001a048000`, `0x0011c80000`, `0x0011c82000` returns zero hits, and `llvm-nm -D` shows
`mmap`/`open` on the kernel device, not on `/dev/mem`. So the register bases are handed to the HAL by the
kernel driver (one mmap page per receiver instance), not baked in - which means the port-2 base is
`0x1a040000 + 0x1000 * 4` by the kernel's own per-instance layout, and the analog half `0x11c84000`
(the vendor device tree's `mipi_rx_ana_csi2a@11c84000`).

The sequence functions write through one base pointer per instance held in the object (`this+0x150`,
`+0x160`, `+0x168`, `+0x170`, `+0x178` select the instance by the port enum), and do read-modify-write
with masks; the offsets visible in `seninf_csi2_setting` are `+0x0`, `+0x4`, `+0x8`, `+0x10`, `+0xc0`.

## Status

The register writes are extracted and stored here verbatim. The **field-level decode** of every offset
(which bit is which, and which of them correspond to the writes our driver already makes) and the
resulting replacement of our start sequence are **not** done; see REPORT.md, note 190.
