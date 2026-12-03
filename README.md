# iOS 16 on the Redmi Note 7 (lavender)

A non-commercial research port of **XNU 8796** (Darwin 22 / iOS 16) and the **iPhone X (D22AP) iOS 16.7.16 userland** to the **Xiaomi Redmi Note 7 / 7S** (`lavender`, Qualcomm SDM660 / Snapdragon 660).

> **Status (2026-12-03, patch `0729`):** Boots to the iOS 16.7.16 lock screen, home screen, and apps with **Adreno 512 GPU acceleration** (`LavenderGPU` + Mesa Freedreno `FD512` via `sweetgl.dylib`), **SDM660 MDP5 hardware double-buffered scanout** at 60 Hz, **WCN3990 Wi-Fi** (`en0` / `Apple80211` bridge + RAM-cached TFTP firmware), **hardware QUP I2C touch**, physical buttons, **USB CDC-NCM networking** (ping, SSH, live UDP kernel log), and **50 MHz 8-bit ADMA2 eMMC**. This is an active research bring-up, not yet a daily driver (Bluetooth, audio, camera, and remaining stability/storage edge cases are in progress). No Apple binaries are distributed in this repository.

Built on top of upstream SDM660/XNU bring-up work (`aLpHa-Git-69/ios-lavender`, `dipa-studio/ios-sweet`, `MakrSas/ios-topaz`, and `pcorezzola/lavender-metal`), this repository tracks the full `lavender` kernel patch series (`0001`–`0729`), CI build/packaging pipeline, and hardware bring-up.

---

## What works

| Area | Status | Notes |
| --- | --- | --- |
| XNU kernel boot | **Works** | `xnu-8796`, `kernel.development.lavender`, Mach-O arm64 |
| CPU bring-up | **Works** | 4× Cortex-A73 Gold (`cpus=4`, 16 KiB pages, `sweetcpul=58`); Silver A53 cores parked (no 16 KiB page support) |
| GICv3 / timers | **Works** | GIC `0x17a00000` / `0x17b00000`, virtual and physical 19.2 MHz timers |
| eMMC (SDCC v5) | **Works** | 50 MHz 8-bit ADMA2 reads (`sweetemmc_mode=2`, patches `0232`, `0233`, `0721`), PIO writes with CMD13 wait (`0192`), HFSX root (`rd=emmcroot0`) |
| Adreno 512 GPU (`LavenderGPU`) | **Works (active bring-up)** | Patches `0720`–`0728`: async GPU ring, 192 MiB early contiguous GPU pool, `lavgpu=30 lavgpuclk=160`, Mesa Freedreno `FD512` (`sweetgl.dylib`), `w30r` surface support |
| Display / MDP5 scanout | **Works** | `AppleCLCD` 1080×2340 portrait, stride 4320, SDM660 MDP5 hardware double-buffered flips via `CTL0` (`0727`–`0729`) with `CTL_FLUSH` vsync sync, partial-rect back-buffer seeding, and scatter-gather GPU dcache flush (`sweetfb_hz=60`) |
| iOS 16.7.16 UI | **Works** | `launchd`, `backboardd`, `SpringBoard`, lock screen, home screen, Settings, Control Center, and stock apps |
| Touch | **Works** | Novatek NT36672A on hardware QUP1 I2C (`sweetouchi2c=1 sweetouchwait=0`, `0600`+ / `0234` 1080×2340 geometry) |
| Physical buttons | **Works** | Power / Volume Up / Volume Down via SDM660 SPMI arbiter v3 (`0201`) |
| USB networking | **Works** | DWC3 + QUSB2 PHY (`0200`, `0210`–`0213`), CDC-NCM (`192.168.7.2`), root SSH (Dropbear, [`docs/SSH.md`](docs/SSH.md)), live UDP 5140 kernel log |
| Wi-Fi (WCN3990) | **In progress (`en0` attached)** | Patches `0722`–`0729`: SDM660 MSS/MODEM PIL auth (`sweetmodem=3`), RPM-SMD v0, GLINK/QRTR, RAM-cached TFTP (`WLANMDSP.MBN`), WLFW + SNOC CE/WMI/HTT stack, early-attached `en0` + `IO80211Controller`/`Apple80211` bridge (`sweetwlan=4`) |
| Battery gauge | **Partial** | Live SPMI fuel-gauge readings (`mV`, `%`, `mA`), with periodic static fallback under SPMI contention |
| RTC | **Partial** | PM660 RTC read (`0220`, removes the 30 s `IORTC` boot stall); CI stamps `sweetrtc=$(date +%s)` |
| Persistent kernel log | **Works** | 4 MiB `SANTONILOG1` ring on the `SYSTEM` partition (`sweetlog=1`) |
| Code signing bring-up | **Works** | `cs_enforcement_disable=1`, `unentitled_ios_sim_launch=1`, `launchd_unsecure_cache=1`, built-in AMFI/AKS stubs + wrap/unwrap (`0725`) |

---

## What does not work yet

| Area | Status | Notes |
| --- | --- | --- |
| Wi-Fi end-to-end stability | **In progress** | Early `en0` attach (`0729`) un-greys Settings → Wi-Fi and Control Center; end-to-end AP scan, WPA2-PSK join, DHCP, and SSR-free stability are under active testing |
| Storage / VM pressure (`dyld`) | **Investigating** | Under heavy memory/I/O pressure, ADMA2 page-in contention can occasionally trigger `dyld` zero-read aborts; instrumentation and hardening are next |
| GPU / compositor polish | **Partial** | 192 MiB contiguous GPU pool (`0728`) and MDP5 sync/seeding/dcache fixes (`0729`) resolve major OOM and tearing/ghosting bugs; edge-case memory pressure on 3 GB RAM units still needs tuning |
| Audio | **Missing** | Uses PM660L analog codec + LPASS/SoundWire + ADSP (not WCD9335). Patch `0500` is a read-only platform probe (`lavaud=1`); see [`docs/AUDIO.md`](docs/AUDIO.md) |
| Bluetooth | **Missing** | No SLIMbus Bluetooth transport; `bluetoothd` respawns without hardware |
| Camera | **Missing** | Camera stack and sensors are not implemented |
| Home screen widgets & Metal wallpapers | **Partial** | Basic Color wallpaper previews work; Metal-heavy wallpapers (Astronomy) and WidgetKit timelines remain limited |
| `preboot` / data volume | **Partial** | `libignition` continues unsealed; `/private/var` lives on the root HFSX partition |

---

## Performance & Graphics

Rendering moved off CoreAnimation's CPU software path (`CA::OGL::SW`) onto the **Adreno 512 GPU** (`LavenderGPU` kernel driver + Mesa Freedreno `FD512` userspace library `sweetgl.dylib`) paired with **SDM660 MDP5 hardware double-buffered scanout**:

| Metric | Current State | How |
| --- | --- | --- |
| GPU pipeline | **Adreno 512 (`FD512`)** | Async GPU ring, 192 MiB early contiguous GPU pool (`0720`–`0728`), `lavgpu=30 lavgpuclk=160` |
| Panel scanout | **60 Hz hardware double-buffered** | SDM660 MDP5 SSPP + `CTL0` `CTL_FLUSH` sync (`0727`–`0729`), `sweetfb_hz=60` |
| eMMC reads | **~16+ MB/s** (was ~465 KB/s PIO) | SDCC v5 50 MHz 8-bit ADMA2 (`0233`, `0721`, `sweetemmc_mode=2`) |
| Touch | **Hardware QUP1 I2C** | Native `LavenderQUPI2C` (`sweetouchi2c=1 sweetouchwait=0`) |
| Boot to lock screen | **~2 min** (was ~23 min) | ADMA2 reads + PM660 RTC stall removal (`0220`, `0233`) |

---

## Milestones

- **2026-12-03 — Early Wi-Fi `en0` attach + MDP5 visual glitch fixes (`0729`).** Attached `en0` + `IO80211Controller`/`lavender_sta` before `wifid` boots so Settings → Wi-Fi is active and Control Center toggles stay responsive; enabled `sweetwlan=4` + `sweetmodem=3` by default in `xnu.yml`. Added MDP5 `CTL_FLUSH` vsync wait before writing `backBuffer()`, front-buffer seeding on partial-rect swaps, and scatter-gather physical segment dcache invalidation for non-contiguous GPU surfaces.
- **2026-12-03 — RAM-cached Wi-Fi TFTP, MDP5 GPU sync & 192 MiB GPU pool (`0728`).** Pre-read `WLANMDSP.MBN` into RAM once on TFTP RRQ to eliminate the 15 s modem `elf_loader` SSR timeout, added GPU idle + dcache flush in `directPresent()`, fixed the `fSurface` alternating-frame skip, and raised the early contiguous GPU pool to 192 MiB.
- **2026-12-02 — SDM660 MDP5 hardware double-buffered scanout & WCN3990 Wi-Fi stack (`0725`–`0727`).** Probed and locked onto ABL's live SDM660 MDP5 SSPP pipe for hardware double-buffered flips via `CTL0` (`0727`), and landed the WCN3990 SNOC radio stack + `en0`/`Apple80211` bridge + AKS wrap/unwrap + `w30r` surfaces (`0725`).
- **2026-11-30 — Adreno 512 GPU pipeline & MSS/GLINK/QRTR modem bring-up (`0720`–`0724`).** Landed async GPU ring, early contiguous GPU pool, eMMC HS200/mode 2 ladder, SDM660 F1+F2 modem PIL auth, RPM-SMD v0, GLINK/QRTR, and WLFW bring-up.
- **2026-11-21 — ADMA2 eMMC reads, touch geometry & SpringBoard home screen (`0232`–`0235`).** Moved SDCC v5 reads to ADMA2 (~23 min → ~2 min boot), fixed `SweetHID` 1080×2340 panel geometry, and brought up SpringBoard and Settings.
- **2026-11-20 — USB CDC-NCM networking, buttons & PM660 RTC (`0200`–`0220`).** Ported DWC3/QUSB2 PHY and SPMI buttons to SDM660, added CDC-NCM networking + UDP console streaming, and removed the 30 s `IORTC` boot stall.
- **2026-11-19 — First XNU boot, eMMC writes & lock screen (`0142`–`0192`).** Brought up 4× Cortex-A73 Gold cores, fixed SDCC v5 PIO writes with CMD13 wait (`0192`), and reached the iOS 16.7.16 lock screen.

---

## Hardware

| | Redmi Note 7 / 7S (`lavender`) |
| --- | --- |
| SoC | Qualcomm SDM660 / Snapdragon 660 |
| CPU | 4× Cortex-A73 Gold + 4× Cortex-A53 Silver (16 KiB pages on Gold only; Silver parked) |
| RAM / storage | 3 GB or 4 GB RAM / 32 GB or 64 GB eMMC 5.1 |
| eMMC controller | Qualcomm SDCC v5 at `0x0c0c4000`, GIC SPI 110 |
| Display | 1080×2340, stride 4320, SDM660 MDSS/MDP5 (`0x0c901000`), ABL framebuffer `0x9d400000` |
| GPU | Qualcomm Adreno 512 (`LavenderGPU` + `sweetgl.dylib` / Mesa Freedreno `FD512`) |
| Wi-Fi | Qualcomm WCN3990 (SNOC) + SDM660 MSS/QDSP6 modem |
| Touch | Novatek NT36672A (QUP1 I2C, `0x62`); Synaptics is the alternative panel |
| PMIC | PM660 / PM660L |
| Bootloader | Unlocked Xiaomi ABL (`fastboot boot` is stubbed on stock ABL) |

See [`docs/HARDWARE.md`](docs/HARDWARE.md) for the full hardware map and constraints.

---

## How it boots

```
Xiaomi ABL
  -> boot/recovery shim (iosboot.img)
  -> XNU 8796 kernel + ADT + boot arguments
  -> HFSX root from userdata (rd=emmcroot0)
  -> launchd -> mount-phase-1/2 -> backboardd (LavenderGPU + sweetgl) -> SpringBoard
  -> iOS 16.7.16 lock screen & home screen
```

Default boot arguments generated by `.github/workflows/xnu.yml`:

```
rd=emmcroot0 emmcrw=1 rootrw=1
cs_enforcement_disable=1 unentitled_ios_sim_launch=1 launchd_unsecure_cache=1
wdt=-1 wdt_test=no_user_checkin cpus=4
lavenderrpm=0 lavenderqup=0 lavgpu=30 lavgpudelay=3 lavgpuclk=160
sweetcpul=58 sweetemmc_mode=2 sweetfb_hz=60 sweetouchi2c=1 sweetouchwait=0
sweetlog=1 cs_debug=2 sweetwlan=4 sweetwlandelay=6 sweetmodem=3 sweetmodemdelay=20
```

Optional overrides can be passed via the `extra_boot_args` workflow input (e.g. `sweetfb_mdp=0` to force single-buffer scanout). See [`docs/BOOT.md`](docs/BOOT.md) for flashing and log-capture details.

---

## Build

This repository contains everything needed to build the `lavender` XNU kernel and boot shim. Apple's XNU source is fetched from Apple's open-source release at build time; Apple binaries (IPSW, ADT, root filesystem) are never included.

1. **Kernel & boot image (`iosboot.img`)**: Run [`.github/workflows/xnu.yml`](.github/workflows/xnu.yml) via `workflow_dispatch` (or push to `xnu/patches/`). It runs host tests + unified-diff validation, builds `kernel.development.lavender` on `macos-15-intel`, and packs `iosboot.img` / `iosboot-quiet.img` (checking the 7,340,032-byte ABL size limit).
2. **Package-only repack**: Supply `kernel_source_run_id` (and optionally `extra_boot_args`) to repack a new boot image in ~1 minute without recompiling XNU.
3. **Root filesystem**: Extract `OS.dmg`, `SystemOS.dmg`, and `AppOS.dmg` from the iPhone X (`D22AP`) iOS 16.7.16 IPSW and build the HFSX image (`22208 MiB` fits 32 GB `lavender` `userdata`).
4. **Flash**: Flash the root image to `userdata` and `iosboot.img` to `boot` / `recovery` (via fastboot or OrangeFox/TWRP `dd`).

See [`docs/BUILD.md`](docs/BUILD.md) for full commands and caveats.

---

## Repository layout

```
README.md                   this file
README.es.md                Spanish summary
docs/                       hardware, build, boot, audio, wifi, achievements, roadmap, legal
xnu/patches/                full XNU patch series (0001-0192 base, 0200-0729 lavender)
  support/                  native IOKit drivers staged post-patch (LavenderQUPI2C, LavenderRPMGLINK)
shim/                       boot shim (Android boot image -> XNU)
resources/lavender_dtb.bin  board DTB accepted by ABL
drivers/                    synced source mirrors of key lavender drivers (display, gpu, wifi, storage, touch, power)
tools/                      shim/ADT/payload builders, log pull/decoder, root helpers
tests/                      patch validation and host tests (SDHCI mock, GPT, log ring, USB/keys)
.github/workflows/xnu.yml   kernel, shim, and userdata CI
```

---

## Credits

- [`aLpHa-Git-69/ios-lavender`](https://github.com/aLpHa-Git-69/ios-lavender) — foundational lavender/whyred XNU tree, eMMC driver, shim, and bring-up notes.
- [`dipa-studio/ios-sweet`](https://github.com/dipa-studio/ios-sweet) — upstream tooling and bring-up methodology.
- [`MakrSas/ios-topaz`](https://github.com/MakrSas/ios-topaz) — reference for A73/A53 topology, MDP scanout, Wi-Fi, and GPU architecture.
- [`pcorezzola/lavender-metal`](https://github.com/pcorezzola/lavender-metal) — Adreno 512 (A5xx) register/PM4 bring-up references.
- [`ry-diffusion/bergamota`](https://github.com/ry-diffusion/bergamota) — `mkiosroot-macos.sh` and shim ideas.
- [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel) — XNU-on-Android methodology reference.
- Apple's open-source XNU (`xnu-8796`) and the iOS 16.7.16 userland (**not** redistributed here).

---

## Legal

This is a non-commercial research project. XNU is open source under the Apple Public Source License; the iOS userland, IPSW, device trees, and other Apple binaries are **not** distributed in this repository. Downloading and using Apple firmware may be subject to Apple's EULA and local law. Do not use this project with personal data or an Apple ID. See [`docs/LEGAL.md`](docs/LEGAL.md).

---

## Contributing

Current high-priority targets:
- End-to-end WCN3990 Wi-Fi scan/WPA2-PSK join and modem SSR stability (`0725`–`0729`).
- Instrumenting and fixing the SDHCI ADMA2 read-path contention behind occasional `dyld` zero-read aborts under memory pressure.
- Audio bring-up (PM660L + LPASS/SoundWire + ADSP, see [`docs/AUDIO.md`](docs/AUDIO.md)).
- Device screenshots from `lavender` running `0729`+ to replace the removed upstream gallery.
