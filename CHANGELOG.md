# Changelog

All notable changes to **HackiOS (iOS 16.5 / XNU 8796.121.2) for Xiaomi Redmi Note 13 Pro 4G (`emerald`)** are documented here.

## [v0.2.0] — 2026-12-31

### Added
- **Native Stereo Speaker Audio (`mtkaudio=1`):**
  - Implemented full MediaTek **MT6789 AFE ADDA** audio playback in `hakios.audio.c` using a 16 KB 48 kHz stereo ring buffer in Audio SRAM (`0x11212000`) enabled via `AFE_AGENT_ON (0x1b00)`, routed `DL1 (I05/I06)` → `ADDA DL (AFE_CONN3/4)` over MTKAIF MOSI (`GPIO 169–172`).
  - Added **MT6366 (`mt6358codec`) PMIC DAC** bring-up via mutex-protected `PWRAP` (enabling `VAUD28`, `DCXO_CW14`, `CLKSQ`, AFUNC SDM FIFO, and both `DAC L` → Handset/RCV + `DAC R` → Lineout).
  - Added **Dual FourSemi FS1815** Class-K stereo amplifier driver on `i2c5 (0x11017000)` (`0x34` & `0x35`, `DEVID = 0x12`), including cold-boot `GPIO 153/67` power-on pulse, music preset tables, and `SYSCTRL = 0x008f`.
  - Connected `/dev/hakios-audio` sink with hardware-cursor-tracked 30 ms ring feeder (pure digital silence when idle, zero buzzing/looping), iOS software volume attenuation & mute support, and lock-free `hakios_mtkaudio_quiesce()` on loader return.

### Fixed
- **~3-Minute Screen Freeze (`loader_return.c`):** Reduced XNU heartbeat interval (`HV_WDT_PET_SECONDS`) from `10 s` to **`2 s`** (`MEMORY_REPORT_BEATS = 30`). Previously, timer coalescing under load delayed a 10 s heartbeat past `xnuloader`'s 12 s `silence_seconds` threshold, triggering false `OTHER_CPU_HUNG` and re-enabling UEFI interrupts on Core 0.
- **1-Hour Auto-Exit (`scripts/boot_ios_usb.py`):** Changed default `--secs` from `3600` to **`0`** (`loader_return_after=0`) so iOS runs indefinitely without returning to `xnuloader`.
- **Non-ASCII Windows Paths (`scripts/boot_ios_usb.py`):** Fixed `UnicodeDecodeError` when running `fastboot` from folders containing Cyrillic/non-UTF-8 characters.

---

## [v0.1.0] — 2026-12-31

### Added
- Initial public release for **Xiaomi Redmi Note 13 Pro 4G (`emerald`, MT6789)** with USB ramdisk boot (`xnuloader`, no microSD card required).
- **Mali-G57 MC2 GPU** clocked to **1000 MHz** (`mali_mhz=1000`) with GICv3 `JOB_IRQ (430)` & `MMU_IRQ (429)`.
- **60 Hz tear-free display** via hardware `OVL0` VBLANK IRQ (`320`), double-buffering (`fb_flip=1`, `ca_vbl=1`), boot `OVL_L0_ADDR` reset, `hakios_fb_quiesce()`, and 6-thread L1-buffered `drawRows()`.
- **Wi-Fi (MT6631 CONNSYS)** with 26 MHz `XO_WCN` fix, warm hot-reload power-cycling, and live SpringBoard signal bar sync.
- **Bluetooth 5.3 (MT6631 `1d_1`)** with `AppleKeyStore` (`aks_keys=1`), `aks_restore`, `keybagd`, `bluetoothd` hooks, and BT 5.3 HCI quirks (`reason=108` & `reason=712` fixed).
- **FocalTech SPI1 touchscreen** tuning (`touch_spi_hz=6000000`, `poll_us=1000`) and **MT6366/MT6358 battery/charging** driver (`mtkbatt=1`).
