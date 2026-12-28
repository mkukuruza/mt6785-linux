# mt6785-linux (`linux-7.3.9` branch)

> **Build tested only.** We built this tree on a build host. The earlier 7.3.9 phone trials used separate development builds. For the POCO M5s results from `7.4.0-p740d`, see [linux-7.4](https://github.com/mkukuruza/mt6785-linux/tree/linux-7.4).
>
> Remove Bluetooth addresses and raw packets before sharing a kernel log. The driver on this branch can print both, even if you turn off packet tracing after startup.

This branch holds Linux 7.3.9 for the MediaTek MT6785 (Helio G90T / Helio G95) in one tree with the in-tree connectivity drivers, TEE, `tools/rosemary-modem`, and `tools/audio-ucm`.

## Changes beyond `main` (`v0.3.0`)

- Linux 7.3.4 through 7.3.9 stable updates, including `usb: mtu3` fixes.
- Build fixes added after the initial 7.3.9 check:
  - Wired `btmtkbtif.ko` back into the in-tree build so `make modules` produces all 965 modules instead of 964.
  - Cleared the two compiler warnings in `drivers/remoteproc/mtk_scp.c` (an unused variable and a print width mismatch).
- Display, GPU, and power sequencing: `drm/mediatek` DSI stop order and dither/postmask component binding, `panfrost` VGPU/SRAM voltage pairing and rounded devfreq keys, `mt6785` MFG clock provider handling, and latched `mt6359` gauge snapshots with rest anchoring.
- Audio fixes credited to `sorumstylXjava/Linux-mainlane-rosemary` and `masterxq/linux`:
  - Inverted MT6359 playback volume controls (`0 = -10 dB`, `18 = +8 dB`, fixing the reversed scale where `0` selected `+8 dB`) with `-10 dB` initial gain, and the `AUD_ZCD` anti-pop ramp on HP, RCV, and LO power changes.
  - `memif_32bit_supported = 0` to fix the `S32_LE` `HD_MODE=2` encoding (not yet playback-tested on our unit), removal of the unknown `"Headset Mic"` jack pin, and `mt6359-accdet` updates (OF match table, non-stalling IRQ clear, and `mediatek,accdet = <&mt6359_accdet>`).
  - `tools/audio-ucm/` with `conf.d/mt6785_mt6359/mt6785_mt6359.conf` and an isolated Speaker path (`Playback_L_DAC`). Do not install this UCM2 profile on `main` (`v0.3.0`), where `0` selects `+8 dB`.
- Modem and wakeup fixes credited to `sorumstylXjava/Linux-mainlane-rosemary`:
  - MT6295 (non-MT6297) DPMAIF register map and DMA barriers while keeping `rx_payload()` bounds checks, the `ccci_ports_ready()` wait, a duplicate `boot=1` guard, and a fix for the `wwan_tx()` double free.
  - `MTK_SCPD_ACTIVE_WAKEUP` on `CONN` and `MD` paired with `device_init_wakeup()` on the modem and `gen4m`, plus `regulator-always-on` on `mt6359_vsim1_ldo_reg` (powers the SIM1 slot rail while `rosemary-modemd` stays at `AT+CFUN=0`).

We left out debugfs register pokes (`codecreg` and `afereg`), prebuilt binaries, and Debian-specific console scripts. Known gaps remaining on this branch: the `btmtkbtif` `BD_ADDR` validation fix lives on `linux-7.4` (not backported here), and the stricter `rosemary-modemd` response parser lives outside both branches.

## Building

```sh
cp configs/mt6785-rosemary.config .config
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image dtbs modules
```

A clean offline build with Clang/LLD 23.1.5 and Rust 1.100.0 produced `Image`, 965 modules, and 121 DTBs with zero warnings in `make Image dtbs modules` (only two standard flex unused-variable warnings in `lexer.lex.c` during `olddefconfig`). The device tree is `arch/arm64/boot/dts/mediatek/mt6785-xiaomi-rosemary.dtb`, and vendor firmware comes from the phone's own vendor partition.

## Credits

- SoC base: Dinolek's [mt6785-mainline](https://github.com/Dinolek/mt6785-mainline) (7.1).
- Same-chip references and credited fixes: [masterxq/linux](https://github.com/masterxq/linux) (`7.3`, Moto G60s) and [sorumstylXjava/Linux-mainlane-rosemary](https://github.com/sorumstylXjava/Linux-mainlane-rosemary).
- AI coding agents helped write our port commits, and each one beyond `main` carries `Assisted-by: LLM` for transparency (see `Documentation/process/generated-content.rst` and `Documentation/process/coding-assistants.rst`).

## Licence

GPL-2.0-only, as the Linux kernel. See `COPYING`.
