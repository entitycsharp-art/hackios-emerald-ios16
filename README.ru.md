<p align="center">
  <a href="README.md">English</a> | <strong>Русский</strong>
</p>

# HackiOS (iOS 16.5 / XNU 8796.121.2) — Redmi Note 13 Pro 4G (`emerald`)

Нативный порт **iOS 16.5** (ядро XNU `xnu-8796.121.2` + Mesa Panfrost OpenGL ES + UEFI `Mu-Silicium` + USB-загрузчик `xnuloader`) для **Xiaomi Redmi Note 13 Pro 4G (`emerald`)**, доведённый и проверенный на реальном устройстве без microSD-карты.

<p align="center">
  <img src="docs/homescreen.png" alt="iOS 16.5 running natively on Xiaomi Redmi Note 13 Pro 4G (emerald)" width="320" />
</p>

> **Важно (DMCA / Legal):** в этом репозитории **нет** проприетарных файлов Apple (IPSW, `system.apfs`, `root.apfs`) и фирменных бинарных прошивок Xiaomi (`/vendor/firmware`). Здесь хранятся только открытый патч (`patches/emerald-fixes.patch`), скрипты сборки/запуска по USB и инструкции, как собрать и запустить iOS 16.5 со своими файлами.

---

## Под какое устройство это сделано

| Параметр | Значение |
|---|---|
| **Смартфон** | Xiaomi Redmi Note 13 Pro 4G (`23117RA68G`, кодовое имя **`emerald`**) |
| **Процессор (SoC)** | MediaTek Helio G99-Ultra (**MT6789**): 2× Cortex-A76 (2.2 ГГц) + 6× Cortex-A55 (2.0 ГГц) |
| **Графика (GPU)** | ARM **Mali-G57 MC2** (разогнан до 1000 МГц, Mesa 25 Panfrost) |
| **Беспроводной чип** | MediaTek CONNSYS **MT6631** (ревизия `1d_1`, Wi-Fi 5 + Bluetooth 5.3) |
| **Тачскрин** | FocalTech (`SPI1`, `runtime ID 56 72`, `1080×2400` @ 16x subpixel) |
| **Экран** | AMOLED `1088×2400` (stride 4352), `disp_ovl0_2l@14006000` (60.21 Гц) |
| **Питание / батарея** | PMIC MT6366/MT6358 (`PWRAP @ 0x10026000`, 5000 мА·ч) |
| **Звук** | MT6789 AFE (`0x11210000`) + ЦАП MT6366 + два стерео-усилителя **FourSemi FS1815** (`i2c5 @ 0x34, 0x35`, `GPIO 153/67`) |
| **microSD-карта** | **Не требуется** — образ `system.apfs` загружается в ОЗУ по USB через `xnuloader` (`fastboot stage`) |

---

## Что работает и что пока нет

| Компонент | Статус | Подробности |
|---|---|---|
| **Загрузка iOS 16.5 по USB** | Работает | `Mu-Silicium` UEFI + `xnuloader` (`mtk_musb`), горячий перезапуск ядра за ~3 сек |
| **Графика (Mali-G57 MC2)** | Работает | `MFGPLL` поднят с 390 до **1000 МГц** (`mali_mhz=1000`), подключены GICv3 `JOB_IRQ (430)` и `MMU_IRQ (429)` |
| **60 Гц и отсутствие разрывов** | Работает | Аппаратный VBLANK IRQ `OVL0 (320)` + двойная буферизация (`fb_flip=1`, `ca_vbl=1`) + ускоренный `drawRows` (6 потоков + L1 burst `memcpy`) |
| **Wi-Fi + индикатор сигнала** | Работает | CONNSYS `XO_WCN` DCXO фикс, ожидание CONNSYS перед Mali, синхронизация `SBWiFiManager` в статус-баре |
| **Bluetooth (MT6631 `1d_1` BT 5.3)** | Работает | `AppleKeyStore` (`aks_keys=1`), `aks_restore`, `keybagd`, инжект в `bluetoothd`, квирки HCI под BT 5.3 (`reason=108` и `reason=712`) |
| **Тачскрин FocalTech** | Работает | `touchscreen=2`, повышенный приоритет потока, 4.33 МГц SPI (`touch_spi_hz=6000000`), фикс сброса `mspi_reset` |
| **Батарея и зарядка** | Работает | `mtkbatt=1` — чтение процента и статуса зарядки через MT6366/MT6358 PWRAP |
| **Кнопки питания / громкости** | Работает | PMIC `TOPSTATUS` + keypad polling |
| **Встроенные стереодинамики** | Работает | `mtkaudio=1` — MT6789 AFE SRAM DMA (48 кГц) → ЦАП MT6366 (L+R) → двойной FourSemi **FS1815** (`0x34` + `0x35`), громкость и mute |
| **Камера и мобильная связь** | Не реализовано | Нет драйвера ISP/сенсора камеры и модема MT6789 |

---

## Что именно исправлено в `patches/emerald-fixes.patch`

Патч сделан поверх коммита `a4421f2` из [`KeremBuilds84/hackios-xnu-kernel-emerald`](https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald) с переносом и доработкой решений из [`iprjkt/tanzanite-xnu-kernel`](https://github.com/iprjkt/tanzanite-xnu-kernel) и [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel):

1. **Mali-G57 MC2 (`xnu/files/bsd/dev/hakios.mali.c`):**
   - Разгон `MFGPLL` до `1000 МГц` (`mali_mhz=1000`, VGPU 850 мВ).
   - Подключение аппаратных GICv3-прерываний `JOB_IRQ (430)` и `MMU_IRQ (429)` с race-free `assert_wait_deadline` в `wait_job()`.
   - Увеличена очередь заданий `MALI_QUEUE` (64 → 512) и синхронизация старта с CONNSYS (`hakios_connsys_wait_settled`).
2. **Дисплей 60 Гц без тирринга (`xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`, `loader_return.c`):**
   - Аппаратный VBLANK `disp_ovl0_2l@14006000` через GICv3 IRQ `320` (60.21 Гц, период 16608 мкс) + фазовая привязка `armVSync()` (`ca_vbl=1`).
   - Двойная буферизация (`fb_flip=1`) в `mblock-14-framebuffer` (`0xfe0d0000`, 31 МБ) через `ml_io_map_unmappable(..., WCOMB)`, с обязательным сбросом `OVL_L0_ADDR` через `kvtophys(fBase)` при старте и `hakios_fb_quiesce()` при выходе в загрузчик.
   - Ускоренный `drawRows()` (6 потоков `fb_threads=6` + L1-буфер строки + блочный `memcpy` в `WCOMB`).
3. **Wi-Fi + CONNSYS (`hakios.connsys.c`, `hakios.apple80211.c`, `userland/src/inject_sb.c`):**
   - Принудительное включение 26 МГц `XO_WCN` (`DCXO_CW00 0x788 |= 0x20`).
   - Чистый power-cycle `connsys_power_off()` при горячем перезапуске ядра, когда `CONN_STA` уже активен.
   - Поддержка прошивок ревизий `1d_1` и `1e_1` + автосинхронизация индикатора уровня сигнала Wi-Fi в SpringBoard (`SBWiFiManager`).
4. **Bluetooth MT6631 `1d_1` BT 5.3 (`hakios.bt.c`, `MiniAppleKeyStore.cpp`, `aks_restore.c`, `inject.c`, `net_test.m`, `rc.launchd`, `build.sh`):**
   - Полная поддержка Keybag (`aks_keys=1`), `/redwood/bin/aks_restore` и запуск `com.apple.mobile.keybagd`.
   - Инжект `libhakios.dylib` в `bluetoothd`, установка `ComputerName` (`iPhone`) и `bt-hook 23`.
   - Два HCI-квирка специально для MT6631 `1d_1` (BT 5.3):
     - В `Read_Local_Supported_Commands`: `packet[7 + 18] |= 0x0c` (устраняет `reason=108: HCI initialization failed`).
     - Маскирование Extended/Periodic LE Advertising в `Read_Local_Supported_Commands` (октеты 36–38) и `LE_Read_Local_Supported_Features` (`0x2003`, байт 1 биты 4–5), чтобы `bluetoothd` не переводил контроллер в Extended-Only режим через `0x204a` и не падал с `reason=712` (`Command Disallowed`) на `0x200b`.
5. **Тачскрин и батарея (`hakios.goodix.c`, `hakios.battery.c`):**
   - Драйвер батареи MT6366/MT6358 (`mtkbatt=1`) с мьютексом PWRAP.
   - Оптимизация FocalTech SPI1 (`touch_spi_hz=6000000`, `poll_us=1000`, `down_looks=4 ms`, фикс `mspi_reset` с `dsb` + паузой и снятие `PAUSE_EN` на последнем пакете).
6. **Нативный стерео-звук (`xnu/files/bsd/dev/hakios.audio.c`, `loader_return.c`):**
   - Полный тракт **MT6789 AFE ADDA** (`mtkaudio=1`): питание SPM AUDIO, кольцевой DMA-буфер 16 КБ 48 кГц в Audio SRAM (`0x11212000`) через `AFE_AGENT_ON (0x1b00)`, маршрутизация `DL1 (I05/I06)` → `ADDA DL (AFE_CONN3/4)` и пины MTKAIF MOSI (`GPIO 169–172`).
   - Инициализация ЦАП **MT6366 (`mt6358codec`)** для обоих каналов (`DAC L` → Handset/RCV, `DAC R` → Lineout) через защищённый мьютексом `PWRAP`.
   - Инициализация обоих стерео-усилителей **FourSemi FS1815** на `i2c5 (0x11017000)` по адресам `0x34` и `0x35` (`DEVID = 0x12`, импульс `GPIO 153/67`, музыкальный пресет + `SYSCTRL = 0x008f`).
   - Интеграция с `/dev/hakios-audio` (фидер с отслеживанием аппаратного курсора DMA, обнуление тишины без треска, плавная регулировка громкости и mute) + безопасный lock-free `hakios_mtkaudio_quiesce()` при выходе в загрузчик.
7. **Стабильность и работа без автовыключения (`loader_return.c`, `scripts/boot_ios_usb.py`):**
   - Частота heartbeat ядра повышена с `10 с` до **`2 с`** (`HV_WDT_PET_SECONDS = 2`, `MEMORY_REPORT_BEATS = 30`), что полностью устранило ложный `OTHER_CPU_HUNG` (порог 12 с в `xnuloader`) и зависание экрана через ~3 минуты.
   - Отключён автовыход через 1 час по умолчанию (`--secs 0` → `loader_return_after=0`) и исправлена работа с не-ASCII путями в `boot_ios_usb.py`.

---

## Как собрать проект (Linux / Ubuntu 24.04)

1. Клонируйте базовый репозиторий на коммит `a4421f2`:
   ```bash
   git clone https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald.git emerald
   cd emerald
   git checkout a4421f2
   ```
2. Примените наш патч:
   ```bash
   git apply /path/to/patches/emerald-fixes.patch
   ```
3. Соберите XNU, `userland` (`root.apfs`), `system.apfs` (из официального IPSW iOS 16.5 для iPhone X `iPhone10,3`), `Mu-Silicium` UEFI и `xnuloader` (`emerald-usb.img`) по стандартной инструкции репозитория HackiOS.
4. Скопируйте собранные файлы в папку `images/` рядом со скриптами:
   - `images/emerald-usb.img`
   - `images/mach.development.bcm2837`
   - `images/root.apfs`
   - `images/system.apfs`

---

## Как запускать на телефоне (Windows, без microSD)

### Требования
- **Разблокированный загрузчик** (Unlocked Bootloader) на Redmi Note 13 Pro 4G (`emerald`).
- Установленные `adb`, `fastboot` (Android Platform Tools) и **Python 3.10+**.
- **Обязательно:** сохраните резервную копию вашего стокового `boot.img` (активный слот, обычно `boot_b`) в `backup/stock-boot.img`!

### Шаг 1 — Вытащить прошивки Wi-Fi и Bluetooth со своего телефона (один раз)
Подключите телефон, загруженный в **Android** (с включённой отладкой по USB и root для доступа к `/vendor/firmware`), и запустите:
```bat
1_pull_wifi_fw.bat
```
Скрипт вытянет фирменные бинарники MT6631 (`soc2_2_ram_mcu/bt/wifi_1d_1_hdr.bin`, `WIFI_RAM_CODE_soc2_2_1d_1.bin` и др.) прямо с вашего телефона и пересоберёт `images/root.apfs`.

### Шаг 2 — Запустить iOS 16.5 по USB
Подключите телефон (в Android или сразу в режиме Fastboot) и запустите:
```bat
2_boot_ios_usb.bat
```
Скрипт прошьёт `images/emerald-usb.img` в `boot`, перезагрузит телефон в `xnuloader`, загрузит `system.apfs` в ОЗУ по USB (~90–120 сек) и запустит iOS 16.5.

При повторных запусках, пока телефон остаётся в `xnuloader` (`system.apfs` уже в ОЗУ), загрузка занимает **~3 секунды**:
```bat
2_boot_ios_usb.bat --skip-ramdisk
```

### Шаг 3 — Снять живой лог и скриншот по USB
Пока iOS работает:
```bat
3_log_and_screenshot.bat
```
Лог и PNG-скриншот сохранятся в папку `logs/`.

### Шаг 4 — Вернуться обратно на Android
Переведите телефон в режим **Fastboot** (`Power + Volume Down`) и запустите:
```bat
4_restore_android.bat
```
Скрипт прошьёт `backup/stock-boot.img` обратно в раздел `boot` и перезагрузит смартфон в Android.

---

## Полезные параметры запуска (`--extra-args`)

- `2_boot_ios_usb.bat --safe --verbose` — запуск без ускорения Mali GPU и с текстовой консолью.
- `2_boot_ios_usb.bat --skip-ramdisk --extra-args "fb_flip=0"` — отключить двойную буферизацию OVL0.
- `2_boot_ios_usb.bat --skip-ramdisk --extra-args "touch_lat=1"` — включить микросекундное профилирование задержки тача и кадров (`tl:` в логе).
- Удержание **5 пальцев на экране 1.5 секунды** — аварийный возврат из iOS в `xnuloader`.

---

## Благодарности и лицензии

- Базовый порт и загрузчик: [`KeremBuilds84/hackios-xnu-kernel-emerald`](https://github.com/KeremBuilds84/hackios-xnu-kernel-emerald)
- Доработки для MediaTek MT6789 / MTK: [`iprjkt/tanzanite-xnu-kernel`](https://github.com/iprjkt/tanzanite-xnu-kernel), [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel)
- Ядро Darwin/XNU распространяется под лицензией Apple Public Source License (APSL); подробности в `LICENSE` и `NOTICE`.
