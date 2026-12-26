# mt6785-linux (`linux-7.3.9` branch)

> Status: host-verified only. We haven't booted or tested this branch on the POCO M5s yet. For the phone-verified Linux 7.3.4 kernel (`v0.3.0`), use `main`.

This branch holds Linux 7.3.9 for the MediaTek MT6785 (Helio G90T / Helio G95) in one self-contained tree that keeps the kernel, in-tree connectivity drivers, TEE, `tools/rosemary-modem`, and `tools/audio-ucm` together.

## What's here beyond `main` (`v0.3.0`)

- Linux 7.3.4 through 7.3.8 to 7.3.9 stable updates, including `usb: mtu3` fixes.
- Display, GPU, and power sequencing work: `drm/mediatek` DSI stop order and dither/postmask component binding, `panfrost` VGPU/SRAM voltage pairing and rounded devfreq keys, `mt6785` MFG clock provider handling, and latched `mt6359` gauge snapshots with qualified rest anchoring.
- Audio fixes credited to `sorumstylXjava/Linux-mainlane-rosemary` and `masterxq/linux`:
  - Inverted MT6359 playback volume controls (`0 = -10 dB`, `18 = +8 dB`, fixing the reversed scale where `0` used to select `+8 dB`) with `-10 dB` initial gain, plus the `AUD_ZCD` anti-pop ramp on HP, RCV, and LO power-up and power-down.
  - `memif_32bit_supported = 0` for clean `S32_LE` playback, removal of the unknown `"Headset Mic"` jack pin, and `mt6359-accdet` updates (OF match table, non-stalling IRQ clear, and `mediatek,accdet = <&mt6359_accdet>`).
  - `tools/audio-ucm/` with `conf.d/mt6785_mt6359/mt6785_mt6359.conf` and an isolated Speaker path (`Playback_L_DAC`).
- Modem and wakeup fixes credited to `sorumstylXjava/Linux-mainlane-rosemary`:
  - MT6295 (non-MT6297) DPMAIF register map and DMA barriers while keeping `rx_payload()` bounds checks, along with the `ccci_ports_ready()` wait, a duplicate `boot=1` guard, and a fix for the `wwan_tx()` double-free.
  - `MTK_SCPD_ACTIVE_WAKEUP` on `CONN` and `MD` paired with `device_init_wakeup()` on the modem and `gen4m`, plus `regulator-always-on` on `mt6359_vsim1_ldo_reg` (this powers only the SIM1 slot rail while `rosemary-modemd` stays at `AT+CFUN=0`).

We left out debugfs register pokes (`codecreg` and `afereg`), prebuilt binaries, and Debian-specific console scripts.

## Building

```sh
cp configs/mt6785-rosemary.config .config
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image dtbs modules
```

The device tree is `arch/arm64/boot/dts/mediatek/mt6785-xiaomi-rosemary.dtb`, and vendor firmware comes from the phone's own vendor partition.

## Credits

- SoC base: Dinolek's [mt6785-mainline](https://github.com/Dinolek/mt6785-mainline) (7.1).
- Same-chip references and credited fixes: [masterxq/linux](https://github.com/masterxq/linux) (`7.3`, Moto G60s) and [sorumstylXjava/Linux-mainlane-rosemary](https://github.com/sorumstylXjava/Linux-mainlane-rosemary).
- Every commit carries `Assisted-by: LLM` per `Documentation/process/coding-assistants.rst`.

## Licence

GPL-2.0, as the Linux kernel. See `COPYING`.
