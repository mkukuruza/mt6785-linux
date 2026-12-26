# mt6785-linux

Mainline Linux 7.3.4 (on `main`) and 7.3.9 (on `linux-7.3.9`) for phones using the MediaTek MT6785 (Helio G90T / Helio G95).

We write the chip support (clocks, pinctrl, power domains, display pipeline, audio, Wi-Fi/Bluetooth/GPS, modem, and camera blocks) for the SoC and keep it separate from the board files, so any MT6785 phone can take it. The board we test on is the Xiaomi POCO M5s / Redmi Note 10S (`rosemary`), and the Redmi Note 8 Pro (`begonia`) device trees from the base come along for the ride.

Everything you need to build lives in this single repository: the kernel tree, the in-tree connectivity drivers (`drivers/misc/mediatek/connectivity`, `btmtkbtif`, `stpgps`), the TEE driver (`drivers/tee/microtrust`), and the userspace tools (`tools/`).

Phones on this chip (44 models by one spec database, send a correction if yours is missing):

- Xiaomi: Redmi Note 8 Pro (begonia), Redmi Note 10S and POCO M5s (rosemary), Redmi Note 11 SE (India)
- Realme: 6, 6i, 6S, 7, 8, Narzo, Narzo 20 Pro, Narzo 30
- Infinix: Zero 8, Zero 8i, Note 10 Pro (and NFC), Zero X, Zero X Neo, Zero X Pro
- Tecno: Camon 16 Premier, Camon 17 Pro, Phantom X
- Motorola Moto G60S, vivo Y73, Micromax In note 2, Gionee M15, HiSense Infinity H50
- BLU and Doogee: BLU G90 Pro, G91 Pro, G91 Max, Doogee S96 Pro, S96 GT, S97 Pro
- Ulefone, Umidigi, and iiiF150: Ulefone Power Armor 13, Umidigi S5 Pro, Bison GT, Bison GT2, A15T, iiiF150 R2022

If you own one, the SoC part should already apply, and a board file (device tree) for your phone is what's left. Issues and pull requests with board files are welcome.

## Status on rosemary (POCO M5s)

"Works" means checked on the phone (`main`, `v0.3.0`), with the evidence named. Anything we haven't checked on the phone isn't marked "Works". For newer host-verified Linux 7.3.9 work (display and GPU power sequencing, coherent MT6359 gauge snapshots, and cherry-picked audio and modem fixes from PR #1), see the `linux-7.3.9` branch.

| Feature | State | How it was checked |
|---|---|---|
| Boot, flashing (`boot_a` via fastboot) | Works | kernel in `boot_a`, `7.3.4-phased2` ran 9+ days (800,417 s uptime) with zero failed units |
| USB networking | Works | SSH over USB gadget Ethernet (rare burst stalls can happen on kernels older than 7.3.8) |
| Internal storage (UFS) | Works | root filesystem on UFS |
| Battery / charging | Partial | MT6360 charger controlled (inhibit and input limit) and held at 45-50 % on the test phone. MT6359 gauge rest-anchor fixes are on `linux-7.3.9` (host-verified only) |
| Volume keys, power key | Works | evtest shows GPIO volume-down and PMIC home key as volume-up |
| Haptics (AW8622) | Works | felt on the phone, strength scaling still open |
| Camera flash (MT6360 FLED) | Partial | channel 1 lights, channel 2 not seen yet |
| Screen (S6E8FC0 AMOLED, DSI) | Works | 35 of 35 bootloader boots with picture, with MMSYS OVL resets restored for cold-boot handover |
| Brightness | Works | levels checked on the phone |
| Touchscreen (FT3418) | Works | touches reported on the phone |
| Audio | In progress | card registers with DCC mic properties and AP-only playback fixes. The volume-scale inversion fix, `AUD_ZCD`, `memif_32bit_supported = 0`, `accdet` binding, and UCM2 are on `linux-7.3.9` (host-verified only, not yet tested on our unit) |
| Cameras | Partial | OV64B40 (64 MP), IMX355 (8 MP), and OV13B10 (front) each capture 6/6 raw RAW10 frames via CAMSV1 (5 Dec), with no libcamera pipeline, ISP, or focus yet |
| Wi-Fi (gen4m) | Works | WPA3 client and reset/reload fixes in-tree, with VCN33_1 held at 3.3 V |
| Wi-Fi hotspot | Works | a laptop joins (WPA2), gets an address, and reaches the internet through the phone |
| Bluetooth | Partial | scan finds devices, connections not checked |
| GPS | Partial | receiver starts and outputs NMEA but tracks 0 satellites, with VCN33_2 held at 2.8 V |
| 3D (Mali-G76, Panfrost) | Works | Panfrost renders on the phone, with GPU LVTS passive cooling bound at 65 C |
| Modem (calls, SMS, data) | In progress | fail-closed `AT+CFUN=0` daemon in `tools/rosemary-modem/`. The MT6295 DPMAIF map, `ccci_ports_ready()`, `wwan_tx()` double-free fix, `VSIM1` rail, and wakeup flags are on `linux-7.3.9` (host-verified only, radio stays off on our unit) |
| Sensors (via SCP) | In progress | SCP L1C staging, CHRE/nanoHub IPI transport, and kfifo software buffer landed |
| Fingerprint | In progress | SOTER shared-memory guard landed, reader not working yet |
| SD card, IR, NFC, FDE, USB OTG | Untested | IR module hot-swap tested without transmission (14 Dec) |

## Branches

- `main`: phone-verified Linux 7.3.4 kernel (`v0.3.0`), with in-tree connectivity, TEE, and tools.
- `linux-7.3.9`: Linux 7.3.9 with December power, display, and gauge work plus cherry-picked PR #1 audio and modem fixes and the MT6359 inverted-volume safety fix (host-verified only, not yet booted on the phone).
- `kit`: earlier Linux 7.3.4 plus the MT6785 SoC base.
- `area/*`: earlier per-subsystem branches from November (`v0.1.0` to `v0.2.2`).

## Building

```sh
cp configs/mt6785-rosemary.config .config
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image dtbs modules
```

`configs/mt6785-rosemary.config` matches the configuration of that branch with the in-tree connectivity and TEE drivers enabled.

The device tree is `arch/arm64/boot/dts/mediatek/mt6785-xiaomi-rosemary.dtb`. Vendor firmware isn't in this repository and comes from the phone's own vendor partition.

## Credits and origin

- SoC base: Dinolek's [mt6785-mainline](https://github.com/Dinolek/mt6785-mainline) (7.1), forward-ported to 7.3.4 and 7.3.9.
- Hardware facts: the phone's own device tree and the Xiaomi / LineageOS MT6785 kernel sources, with each commit naming its source.
- Same-chip prior art: [masterxq/linux](https://github.com/masterxq/linux) (branch `7.3`, Moto G60s) and [sorumstylXjava/Linux-mainlane-rosemary](https://github.com/sorumstylXjava/Linux-mainlane-rosemary) (audio and modem fixes credited on `linux-7.3.9`).
- We write this code with AI coding agents and publish it under the maintainer's account, so every commit carries `Assisted-by: LLM` per `Documentation/process/coding-assistants.rst`.

## Licence

GPL-2.0, as the Linux kernel. See `COPYING`.
