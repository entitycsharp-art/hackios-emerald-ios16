<p align="center">
  <strong>English</strong> | <a href="README.ru.md">Русский</a>
</p>

# HackiOS (iOS 16.5 / XNU 8796.121.2) — Xiaomi Redmi Note 13 Pro 4G (`emerald`)

Native **iOS 16.5** bring-up (Darwin/XNU `xnu-8796.121.2` + Mesa 25 Panfrost OpenGL ES + `Mu-Silicium` UEFI + `xnuloader` USB ramdisk boot) for the **Xiaomi Redmi Note 13 Pro 4G (`emerald`, MediaTek Helio G99-Ultra / MT6789)** — verified live on real hardware with **no microSD card required**.

<p align="center">
  <img src="docs/homescreen.png" alt="iOS 16.5 running natively on Xiaomi Redmi Note 13 Pro 4G (emerald)" width="320" />
</p>

> **Legal / DMCA Notice:** This repository contains **no** Apple proprietary images (`system.apfs`, IPSW, `root.apfs`) and **no** Xiaomi vendor firmware binaries (`/vendor/firmware`). It ships only the open-source patch (`patches/emerald-fixes.patch`), USB boot/helper scripts, and build/boot instructions for use with your own device and IPSW.

---

## Target Hardware

| Component | Hardware |
|---|---|
| **Device** | Xiaomi Redmi Note 13 Pro 4G (`23117RA68G`, codename **`emerald`**) |
| **SoC** | MediaTek Helio G99-Ultra (**MT6789**): 2× Cortex-A76 @ 2.2 GHz + 6× Cortex-A55 @ 2.0 GHz |
| **GPU** | ARM **Mali-G57 MC2** (clocked to **1000 MHz**, Mesa 25 Panfrost) |
| **Wireless (CONNSYS)** | MediaTek **MT6631** (`1d_1` revision — Wi-Fi 5 + Bluetooth 5.3) |
| **Touchscreen** | FocalTech (`SPI1`, `runtime ID 56 72`, `1080×2400` @ 16× subpixel) |
| **Display** | AMOLED `1088×2400` (stride 4352), `disp_ovl0_2l@14006000` (60.21 Hz) |
| **PMIC / Battery** | MT6366 / MT6358 (`PWRAP @ 0x10026000`, 5000 mAh) |
| **Audio** | MT6789 AFE (`0x11210000`) + MT6366 PMIC DAC + Dual **FourSemi FS1815** stereo Class-K SmartPAs (`i2c5 @ 0x34, 0x35`, `GPIO 153/67`) |
| **Storage / Boot** | **No microSD needed** — `system.apfs` is staged directly into phone RAM over USB via `xnuloader` (`fastboot stage`) |

---

## Hardware Status (Verified on Real `emerald`)

| Feature | Status | Notes |
|---|---|---|
| **USB Boot (`xnuloader`)** | Working | `Mu-Silicium` UEFI + `mtk_musb`, ~3 s warm kernel hot-reloads while `system.apfs` stays in RAM |
| **Mali-G57 MC2 GPU** | Working | `MFGPLL` raised from 390 MHz to **1000 MHz** (`mali_mhz=1000`) + GICv3 `JOB_IRQ (430)` & `MMU_IRQ (429)` |
| **60 Hz Tear-Free Display** | Working | Hardware `OVL0` VBLANK GICv3 IRQ (`320`, 60.21 Hz) + double-buffering (`fb_flip=1`, `ca_vbl=1`) + 6-thread L1-buffered `drawRows` |
| **Wi-Fi + Signal Bars** | Working | CONNSYS `XO_WCN` DCXO fix, CONNSYS-before-Mali SPM ordering, live SpringBoard `SBWiFiManager` status bar sync |
| **Bluetooth (MT6631 `1d_1` BT 5.3)** | Working | `AppleKeyStore` (`aks_keys=1`), `aks_restore`, `keybagd`, `bluetoothd` hooks, BT 5.3 HCI quirks (`reason=108` & `reason=712` fixed) |
| **FocalTech Touchscreen** | Working | `touchscreen=2`, elevated kernel thread priority, 4.33 MHz SPI (`touch_spi_hz=6000000`), `mspi_reset` timing fix |
| **Battery & Charging** | Working | `mtkbatt=1` — percentage and charging state via mutex-guarded MT6366/MT6358 PWRAP |
| **Hardware Buttons** | Working | Power + Volume Up/Down via PMIC `TOPSTATUS` and keypad polling |
| **Built-in Stereo Speakers** | Working | `mtkaudio=1` — MT6789 AFE SRAM DMA (48 kHz) → MT6366 DAC L/R → dual FourSemi **FS1815** (`0x34` + `0x35`), system volume & mute |
| **Camera & Cellular** | Not yet | No MT6789 camera ISP/sensor or modem driver |

---

## Key Fixes Included in `patches/emerald-fixes.patch`

Built on top of [`KeremBuilds84/hackios-xnu-kernel-emerald`](https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald) (`a4421f2`), integrating and extending MT6789/MTK work from [`iprjkt/tanzanite-xnu-kernel`](https://github.com/iprjkt/tanzanite-xnu-kernel) and [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel):

1. **Mali-G57 MC2 (`xnu/files/bsd/dev/hakios.mali.c`):**
   - Raises `MFGPLL` to **1000 MHz** (`mali_mhz=1000`, `VGPU` 850 mV).
   - Attaches MT6789 GICv3 **`JOB_IRQ (430)`** and **`MMU_IRQ (429)`** with race-free `assert_wait_deadline` wakeups in `wait_job()`.
   - Expands `MALI_QUEUE` (64 → 512) and waits for `hakios_connsys_wait_settled()` before touching SPM `MFG0..3`.
2. **Tear-Free 60 Hz Display (`xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`, `loader_return.c`):**
   - Attaches hardware **`disp_ovl0_2l@14006000` VBLANK GICv3 IRQ (`320`)** (16608 µs period / 60.21 Hz) and phase-locks `armVSync()` (`ca_vbl=1`).
   - Implements **OVL0 double-buffering (`fb_flip=1`)** inside `mblock-14-framebuffer` (`0xfe0d0000`, 31 MB) via `ml_io_map_unmappable(..., WCOMB)`, resetting `OVL_L0_ADDR` from `kvtophys(fBase)` on boot and restoring it in `hakios_fb_quiesce()` on loader return.
   - Accelerates `drawRows()` with 6 worker threads (`fb_threads=6`) and an L1 stack row buffer flushed with burst `memcpy` into `WCOMB`.
3. **Wi-Fi & CONNSYS (`hakios.connsys.c`, `hakios.apple80211.c`, `userland/src/inject_sb.c`):**
   - Forces 26 MHz `XO_WCN` (`DCXO_CW00 0x788 |= 0x20`) to prevent MCU stalls on `cos_initialize_phase2`.
   - Cleanly power-cycles CONNSYS via `connsys_power_off()` when already powered on warm hot-reloads.
   - Supports `1d_1` and `1e_1` firmware revisions and syncs SpringBoard `SBWiFiManager` signal strength bars from `SCDynamicStore`.
4. **Bluetooth on MT6631 `1d_1` BT 5.3 (`hakios.bt.c`, `MiniAppleKeyStore.cpp`, `aks_restore.c`, `inject.c`, `net_test.m`, `rc.launchd`, `build.sh`):**
   - Enables full `AppleKeyStore` keybag support (`aks_keys=1`), `/redwood/bin/aks_restore`, and `com.apple.mobile.keybagd`.
   - Injects `libhakios.dylib` into `bluetoothd`, sets `ComputerName` (`iPhone`), and installs `bt-hook 23`.
   - Adds two HCI quirks specific to MT6631 `1d_1` (BT 5.3):
     - Sets `packet[7 + 18] |= 0x0c` in `Read_Local_Supported_Commands` (fixes `reason=108: HCI initialization failed`).
     - Masks Extended/Periodic LE Advertising bits in `Read_Local_Supported_Commands` (octets 36–38) and `LE_Read_Local_Supported_Features` (`0x2003`, byte 1 bits 4–5) so `bluetoothd` does not lock the controller into Extended-Only mode via `0x204a` and abort on legacy `0x200b` (`reason=712: Command Disallowed`).
5. **Battery & Touch (`hakios.battery.c`, `hakios.goodix.c`):**
   - Adds mutex-protected MT6366/MT6358 battery/charging driver (`mtkbatt=1`).
   - Tunes FocalTech SPI1 (`touch_spi_hz=6000000`, `poll_us=1000`, `down_looks=4 ms`, `mspi_reset` DSB+delay, clean `PAUSE_EN` clearing on final chunk).
6. **Native Stereo Speaker Audio (`xnu/files/bsd/dev/hakios.audio.c`, `loader_return.c`):**
   - Full MediaTek **MT6789 AFE ADDA** playback path (`mtkaudio=1`): powers SPM AUDIO domain, configures Audio SRAM (`0x11212000`) 16 KB 48 kHz stereo DL1 ring buffer via `AFE_AGENT_ON (0x1b00)`, routes `DL1 (I05/I06)` → `ADDA DL (AFE_CONN3/4)` + MTKAIF MOSI pins (`GPIO 169–172`).
   - Brings up **MT6366 (`mt6358codec`) PMIC DAC** (both `DAC L` → Handset/RCV and `DAC R` → Lineout) over the mutex-guarded `PWRAP` interface.
   - Drives both **FourSemi FS1815** Class-K stereo speaker amplifiers on `i2c5 (0x11017000)` at `0x34` & `0x35` (`DEVID = 0x12`, `GPIO 153/67` power-on pulse, full music preset + `SYSCTRL = 0x008f`).
   - Registers `/dev/hakios-audio` sink with hardware-cursor-tracked 30 ms ring feeder (pure digital silence when idle, software volume attenuation & mute) and lock-free `hakios_mtkaudio_quiesce()` on loader return.
7. **Stability & Endless Runtime (`loader_return.c`, `scripts/boot_ios_usb.py`):**
   - Reduces XNU heartbeat interval from `10 s` to **`2 s`** (`HV_WDT_PET_SECONDS = 2`, `MEMORY_REPORT_BEATS = 30`), preventing false `OTHER_CPU_HUNG` timeouts against `xnuloader`'s 12-second `silence_seconds` threshold that caused freezes after ~3 minutes.
   - Disables the 1-hour auto-exit timer by default (`--secs 0` → `loader_return_after=0`) and fixes UTF-8/Cyrillic path decoding in `boot_ios_usb.py`.

---

## Building from Source (Ubuntu 24.04)

1. Clone the upstream repository at commit `a4421f2`:
   ```bash
   git clone https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald.git emerald
   cd emerald
   git checkout a4421f2
   ```
2. Apply the patch:
   ```bash
   git apply /path/to/patches/emerald-fixes.patch
   ```
3. Build XNU (`mach.development.bcm2837`), `userland` (`root.apfs`), `system.apfs` (from an official iOS 16.5 `iPhone10,3` IPSW), `Mu-Silicium` UEFI, and `xnuloader` (`emerald-usb.img`) following the upstream HackiOS build docs.
4. Place the resulting artifacts into `images/`:
   - `images/emerald-usb.img`
   - `images/mach.development.bcm2837`
   - `images/root.apfs`
   - `images/system.apfs`

---

## Booting on `emerald` (Windows, No microSD)

### Prerequisites
- **Unlocked bootloader** on Redmi Note 13 Pro 4G (`emerald`).
- `adb`, `fastboot` (Android Platform Tools), and **Python 3.10+**.
- **Back up your stock `boot.img`** (active slot, typically `boot_b`) to `backup/stock-boot.img` before flashing anything.

### Step 1 — Pull Your Device's Wi-Fi / Bluetooth Firmware (Once)
With the phone booted into **Android** (USB debugging enabled + root access to `/vendor/firmware`):
```bat
1_pull_wifi_fw.bat
```
This pulls your MT6631 `1d_1` (or `1e_1`) firmware binaries from `/vendor/firmware` and rebuilds `images/root.apfs`.

### Step 2 — Boot iOS 16.5 Over USB
With the phone connected in Android or Fastboot:
```bat
2_boot_ios_usb.bat
```
This flashes `images/emerald-usb.img` to `boot`, reboots into `xnuloader`, stages `system.apfs` into RAM (~90–120 s), and launches iOS 16.5.

For subsequent kernel/root hot-reloads while `system.apfs` remains resident in RAM (**~3 s boot**):
```bat
2_boot_ios_usb.bat --skip-ramdisk
```

### Step 3 — Grab Live Logs & Screenshots Over USB
```bat
3_log_and_screenshot.bat
```
Saves both the live kernel/userland log and a full-resolution PNG screenshot into `logs/`.

### Step 4 — Return to Stock Android
Boot into **Fastboot** (`Power + Volume Down`) and run:
```bat
4_restore_android.bat
```
Flashes `backup/stock-boot.img` back to `boot` and reboots into Android.

---

## Useful Boot Flags (`--extra-args`)

- `2_boot_ios_usb.bat --safe --verbose` — disable Mali GPU acceleration and show verbose console output.
- `2_boot_ios_usb.bat --skip-ramdisk --extra-args "fb_flip=0"` — disable OVL0 double-buffering.
- `2_boot_ios_usb.bat --skip-ramdisk --extra-args "touch_lat=1"` — enable microsecond touch-to-display latency tracing (`tl:` lines).
- **Hold 5 fingers on the screen for 1.5 s** — emergency return from iOS back to `xnuloader`.

---

## Credits & Licenses

- Base `emerald` port & loader: [`KeremBuilds84/hackios-xnu-kernel-emerald`](https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald)
- MT6789 / MTK references: [`iprjkt/tanzanite-xnu-kernel`](https://github.com/iprjkt/tanzanite-xnu-kernel), [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel)
- Darwin/XNU kernel sources are covered by the Apple Public Source License (APSL); see `LICENSE` and `NOTICE`.
